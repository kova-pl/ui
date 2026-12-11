#include "kova/ui_host/android_host.hpp"
#include "kova/common/json.hpp"

#include <array>
#include <cstring>
#include <iostream>
#include <memory>
#include <source_location>
#include <stdexcept>
#include <string>
#include <vector>

using namespace kova::ui;
using namespace kova::ui_host;
using kova::common::JsonReader;

namespace {

void check(bool condition, std::source_location at = std::source_location::current()) {
    if (!condition) throw std::runtime_error("Android host check failed at line " + std::to_string(at.line()));
}

class Reader {
public:
    explicit Reader(std::span<const std::byte> bytes) : bytes_(bytes) {}

    template<class T>
    T take() {
        check(bytes_.size() >= sizeof(T));
        T value;
        std::memcpy(&value, bytes_.data(), sizeof(T));
        bytes_ = bytes_.subspan(sizeof(T));
        return value;
    }

    void command(AndroidMountOpcode code, NodeId id) {
        check(take<AndroidMountOpcode>() == code);
        check(take<NodeId>() == id);
    }

    std::string_view string() {
        const auto size = take<uint32_t>();
        check(size <= bytes_.size());
        const std::string_view result(reinterpret_cast<const char*>(bytes_.data()), size);
        bytes_ = bytes_.subspan(size);
        return result;
    }

    bool empty() const { return bytes_.empty(); }

private:
    std::span<const std::byte> bytes_;
};

void mount_frames() {
    std::vector<std::vector<std::byte>> frames;
    bool marked = false;
    AndroidNativeHost host({
        .submit = [&](auto bytes) { frames.emplace_back(bytes.begin(), bytes.end()); },
        .measure = [](auto text, uint32_t font, float size, float width) {
            check(text == "10.5" && font == (kAndroidTabularNums | 2) && size == 14 && width == 80);
            return ShapedText{37, 14, 1};
        },
        .has_marked_text = [&] { return marked; },
    });
    check(host.measure_text("10.5", kAndroidTabularNums | 2, 14, 80) == ShapedText{37, 14, 1});

    const NodeId root = 1;
    const NodeId id = 2;
    const NodeId sibling = 3;
    const std::string input_text("a\0😀", 6);

    FrameArena arena;
    auto push_create = [&](NodeId nid, NodeId parent, PrimitiveKind prim, Role role, std::string_view name, uint8_t flags = 0) {
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_CREATE_NODE;
        op.node_id = nid;
        op.payload.create = {{parent, 0}, nid, static_cast<uint8_t>(prim), static_cast<uint8_t>(role),
                             flags, 0, arena.copy_string(name), {}};
        arena.push(op);
    };
    auto push_bounds = [&](NodeId nid, Rect r) {
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_SET_BOUNDS;
        op.node_id = nid;
        op.payload.bounds = {r, 0.0f, 0u};
        arena.push(op);
    };

    push_create(root, kNoNode, PrimitiveKind::Scroll, Role::Group, "Root");
    push_bounds(root, {0, 0, 180, 150});

    push_create(id, root, PrimitiveKind::Input, Role::TextBox, "Édit", BOUNDARY_REPAINT_LAYER);
    push_bounds(id, {0, 0, 160, 32});
    {
        KovaMountOp top{};
        top.opcode = KOVA_MOUNT_SET_TEXT;
        top.node_id = id;
        top.payload.text = {arena.copy_string(input_text), kAndroidTabularNums, 14.0f, 0, 0, 0, 0};
        arena.push(top);

        KovaMountOp pop{};
        pop.opcode = KOVA_MOUNT_SET_PAINT;
        pop.node_id = id;
        pop.payload.paint.bg = 0x102030ff;
        arena.push(pop);

        KovaMountOp cop{};
        cop.opcode = KOVA_MOUNT_SET_COMPOSITE;
        cop.node_id = id;
        Composite comp{};
        comp.tx = 10.0f;
        cop.payload.composite = comp;
        arena.push(cop);

        KovaMountOp lop{};
        lop.opcode = KOVA_MOUNT_SET_REPAINT_LAYER;
        lop.node_id = id;
        lop.payload.repaint_layer = 1;
        arena.push(lop);
    }

    push_create(sibling, root, PrimitiveKind::Overlay, Role::Dialog, "Sheet");
    push_bounds(sibling, {10, 10, 80, 40});

    const auto batch = arena.seal();
    const std::array<AndroidMountUpdate, 3> extensions{
        AndroidScroll{root, 1.4f, 29.7f, true},
        AndroidDialogUpdate{sibling, AndroidDialog::BottomSheet, "Sheet"},
        AndroidGpuSurface{root, true},
    };
    host.set_human_editing(true);
    host.apply(batch, extensions);
    check(frames.size() == 1);
    Reader reader(frames.back());
    check(reader.take<uint32_t>() == kAndroidMountMagic);
    check(reader.take<uint32_t>() == frames.back().size());
    check(reader.take<uint32_t>() == batch.size() + extensions.size());
    check(reader.take<uint32_t>() == 1 && host.is_human_editing());
    for (uint32_t i = 0; i < batch.size(); ++i) {
        const auto op = batch.op(i);
        reader.command(static_cast<AndroidMountOpcode>(op.opcode), op.node_id);
        switch (static_cast<MountOpcode>(op.opcode)) {
        case MountOpcode::CreateNode:
            check(reader.take<NodeId>() == op.payload.create.placement.parent);
            check(reader.take<NodeId>() == op.payload.create.placement.before);
            check(reader.take<uint8_t>() == op.payload.create.primitive);
            check(reader.take<uint8_t>() == op.payload.create.role);
            check(reader.take<uint8_t>() == op.payload.create.boundary_flags);
            check(reader.string() == batch.string(op.payload.create.name));
            break;
        case MountOpcode::SetBounds:
            check(reader.take<KovaMountBounds>().rect == op.payload.bounds.rect);
            break;
        case MountOpcode::SetText:
            check(reader.take<uint32_t>() == kAndroidTabularNums);
            check(reader.take<float>() == 14 && reader.string() == input_text);
            break;
        case MountOpcode::SetPaint:
            check(reader.take<Paint>() == op.payload.paint);
            break;
        case MountOpcode::SetComposite:
            check(reader.take<Composite>() == op.payload.composite);
            break;
        case MountOpcode::SetRepaintLayer:
            check(reader.take<uint8_t>() == op.payload.repaint_layer);
            break;
        default:
            throw std::runtime_error("unexpected initial mount operation");
        }
    }
    reader.command(AndroidMountOpcode::Scroll, root);
    check(reader.take<float>() == 1.4f && reader.take<float>() == 29.7f && reader.take<uint8_t>() == 1);
    reader.command(AndroidMountOpcode::Dialog, sibling);
    check(reader.take<AndroidDialog>() == AndroidDialog::BottomSheet && reader.string() == "Sheet");
    reader.command(AndroidMountOpcode::GpuSurface, root);
    check(reader.take<uint8_t>() == 1 && reader.empty());

    FrameArena changes;
    KovaMountOp move{};
    move.opcode = KOVA_MOUNT_MOVE_NODE;
    move.node_id = id;
    move.payload.move = KovaMountPlacement{root, sibling};
    changes.push(move);
    KovaMountOp rem{};
    rem.opcode = KOVA_MOUNT_REMOVE_NODE;
    rem.node_id = sibling;
    changes.push(rem);
    host.apply(changes.seal());
    reader = Reader(std::span(frames.back()).subspan(16));
    reader.command(AndroidMountOpcode::Move, id);
    check(reader.take<NodeId>() == root && reader.take<NodeId>() == sibling);
    reader.command(AndroidMountOpcode::Remove, sibling);
    check(reader.empty());

    host.set_human_editing(false);
    marked = true;
    check(host.has_marked_text() && host.is_human_editing());
    marked = false;
    host.flush_deferred_text();
    reader = Reader(std::span(frames.back()).subspan(8));
    check(reader.take<uint32_t>() == 0 && reader.take<uint32_t>() == 0 && reader.empty());

    FrameArena bad_arena;
    KovaMountOp bad_op{};
    bad_op.opcode = 255;
    bad_op.node_id = id;
    bad_arena.push(bad_op);
    try {
        host.apply(bad_arena.seal());
        check(false);
    } catch (const std::invalid_argument&) {
        check(frames.size() == 3);
    }
}

void scene_agent_and_hit_test() {
    AndroidNativeHost host({
        .submit = [](auto) {},
        .measure = [](auto, auto, auto, auto) { return ShapedText{60, 14, 1}; },
    });
    FrameArena arena;
    KovaMountOp c_root{};
    c_root.opcode = KOVA_MOUNT_CREATE_NODE;
    c_root.node_id = 1;
    c_root.payload.create = {{kNoNode, 0}, 1, static_cast<uint8_t>(PrimitiveKind::View), static_cast<uint8_t>(Role::Group),
                             0, 0, arena.copy_string("Settings"), {}};
    arena.push(c_root);
    KovaMountOp b_root{};
    b_root.opcode = KOVA_MOUNT_SET_BOUNDS;
    b_root.node_id = 1;
    b_root.payload.bounds = {{0, 0, 200, 120}, 0, 0};
    arena.push(b_root);

    KovaMountOp c_in{};
    c_in.opcode = KOVA_MOUNT_CREATE_NODE;
    c_in.node_id = 2;
    c_in.payload.create = {{1, 0}, 2, static_cast<uint8_t>(PrimitiveKind::Input), static_cast<uint8_t>(Role::TextBox),
                           0, 0, arena.copy_string("Project name"), {}};
    arena.push(c_in);
    KovaMountOp b_in{};
    b_in.opcode = KOVA_MOUNT_SET_BOUNDS;
    b_in.node_id = 2;
    b_in.payload.bounds = {{12, 16, 120, 28}, 0, 0};
    arena.push(b_in);
    KovaMountOp t_in{};
    t_in.opcode = KOVA_MOUNT_SET_TEXT;
    t_in.node_id = 2;
    t_in.payload.text = {arena.copy_string("fn main()"), 0, 14.0f, 0, 0, 0, 0};
    arena.push(t_in);
    const TextSpanRun spans[2] = {{0, 2, 0xc084fcff, 0, 1}, {3, 4, 0x60a5faff, 0, 0}};
    KovaMountOp s_in{};
    s_in.opcode = KOVA_MOUNT_SET_TEXT_SPANS;
    s_in.node_id = 2;
    s_in.payload.text_spans = arena.copy_text_spans(spans);
    arena.push(s_in);

    host.apply(arena.seal());
    check(host.text_spans_of(2).size() == 2);
    check(host.hit_test({200, 120}, 40, 24) == 2u);

    const auto snap = JsonReader(host.agent_snapshot()).read();
    check(!snap.items().empty());

    host.set_human_editing(true);
    check(host.agent_act(R"({"ref":"n2","action":"set_value","args":"blocked"})").find("human_editing") != std::string::npos);
    host.set_human_editing(false);
    check(host.agent_act(R"({"ref":"n2","action":"set_value","args":"Updated"})").find("\"ok\":true") != std::string::npos);
    check(host.agent_query(R"({"text":"Project"})").find("Updated") != std::string::npos);
}

} // namespace

int main() {
    mount_frames();
    scene_agent_and_hit_test();
    std::cout << "PASS test_ui_host_android\n";
    return 0;
}
