#include "kova/ui_host/android_host.hpp"
#include "kova/common/json.hpp"

#include <array>
#include <iostream>
#include <memory>
#include <source_location>

using namespace kova::ui;
using namespace kova::ui_host;
using namespace kova::view_backend;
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
    LayoutPipeline layout({180, 150});
    const auto root = layout.create_node(kNoNode, {.primitive = PrimitiveKind::Scroll});
    NodeSpec input{.primitive = PrimitiveKind::Input, .role = Role::TextBox, .name = "Édit",
                   .text = std::string("a\0😀", 6)};
    input.style.font_token = kAndroidTabularNums;
    input.style.paint.bg = 0x102030ff;
    input.style.composite.tx = 10;
    input.style.repaint_boundary = true;
    const auto id = layout.create_node(root, input);
    const auto sibling = layout.create_node(root, {.primitive = PrimitiveKind::Overlay});
    const auto batch = layout.commit();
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
            check(reader.take<float>() == 14 && reader.string() == input.text);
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
    KovaMountOp move{.opcode = KOVA_MOUNT_MOVE_NODE, .node_id = id};
    move.payload.move = {root, sibling};
    changes.push(move);
    changes.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = sibling});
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

    changes.push({.opcode = 255, .node_id = id});
    try {
        host.apply(changes.seal());
        check(false);
    } catch (const std::invalid_argument&) {
        check(frames.size() == 3);
    }
}

void agent_bridge() {
    std::vector<std::string> prompts;
    bool approved = true;
    bool expect_authorized = false;
    AndroidNativeHost host({
        .submit = [](auto) {},
        .measure = [](auto, auto, auto, auto) { return ShapedText{}; },
        .confirm = [&](auto prompt, auto deadline, auto cancel) {
            check(deadline > std::chrono::steady_clock::now() && !cancel.stop_requested());
            prompts.emplace_back(prompt);
            return approved ? AgentDecision::Allow : AgentDecision::Deny;
        },
    });
    ViewHirUnit hir;
    auto& nodes = hir.templates.emplace_back(ViewTemplate{1, {}}).nodes;
    nodes.resize(4);
    for (uint32_t i = 0; i < nodes.size(); ++i) {
        nodes[i].structural_slot_id = i + 1;
        if (i) nodes[0].children.push_back({ChildKind::Node, i});
    }
    hir.callback_imports.push_back({1, 101, CallbackRole::AgentActionEntry, true, "set_value"});
    hir.agent_descriptors = {
        {.template_id = 1, .structural_slot_id = 1, .component_kind = "Tabs", .label = "Settings",
         .origin = AgentValueOrigin::Public, .agent_flags = FLAG_REVEALS_CHILDREN},
        {.template_id = 1, .structural_slot_id = 2, .component_kind = "Input", .label = "Project name",
         .section_chain = {"Settings"}, .value_domain = {.kind = AgentDomainKind::Text},
         .origin = AgentValueOrigin::Public, .actions = {{"set_value", 0, {CodecId::GermanString24}}}},
        {.template_id = 1, .structural_slot_id = 3, .component_kind = "Input", .label = "API token",
         .section_chain = {"Settings"}, .origin = AgentValueOrigin::Sensitive},
        {.template_id = 1, .structural_slot_id = 4, .component_kind = "Input", .label = "Recovery codes",
         .section_chain = {"Settings"}, .policy_kind = AgentPolicy::Hidden,
         .origin = AgentValueOrigin::Public},
    };
    const auto view = serialize_view_hir_json(hir);
    AndroidAgentBridge bridge(view, generate_view_hir_agent_sidecar(view), &host,
        {.require_approval = true, .authorize_expect = [&](auto&) { return expect_authorized; }});
    bool open = false;
    const auto root = bridge.mount({.template_id = 1, .structural_slot_id = 1,
        .read = [&] { return AgentState{.is_open = open}; },
        .disclose = [&](const AgentInvocation& call) {
            check(call.reveal);
            open = true;
            return [&] { open = false; };
        }});
    const auto literal = [](std::string value) { return Literal{CodecId::GermanString24, 0, std::move(value)}; };
    AgentState project{.value = literal("Original")};
    size_t writes = 0;
    bridge.mount({.template_id = 1, .structural_slot_id = 2, .parent = root,
        .read = [&] { return project; },
        .dispatch = [&](const AgentInvocation& call, auto) {
            ++writes;
            check(call.change.source == ChangeSource::Agent && call.expected_version == project.version);
            project.value = call.args.front();
            ++project.version;
            return AgentDispatch{.committed = true};
        }});
    bridge.mount({.template_id = 1, .structural_slot_id = 3, .parent = root,
        .read = [&] { return AgentState{.value = literal("private-token"), .is_set = true}; }});
    bridge.mount({.template_id = 1, .structural_slot_id = 4, .parent = root});
    check(bridge.snapshot().find("private-token") == std::string::npos);
    check(bridge.query(R"({"text":"Recovery"})").find("Recovery codes") == std::string::npos);

    const auto set = [&] {
        auto reply = bridge.act(R"({"steps":[{"ref":"Settings > Project name","action":"set_value","args":["New"]}]})");
        return JsonReader(reply).read().at("ok").flag();
    };
    approved = false;
    check(!set() && !open && writes == 0 && prompts.size() == 1);
    approved = true;
    host.set_human_editing(true);
    check(!set() && !open && writes == 0 && prompts.size() == 1);
    host.set_human_editing(false);
    check(set() && open && writes == 1 && prompts.size() == 3);
    check(bridge.query(R"({"text":"project"})").find("Project name") != std::string::npos);
    check(bridge.snapshot().find("[redacted]") != std::string::npos);
    const auto expect = [&] {
        auto reply = bridge.act(R"({"steps":[{"ref":"Settings > Project name","action":"expect","args":["New"]}]})");
        return JsonReader(reply).read().at("ok").flag();
    };
    check(!expect());
    expect_authorized = true;
    check(expect() && prompts.size() == 3 && writes == 1);
    check(bridge.unmount(root));
    check(!set());
}

void human_editing_blocks_secret_dispatch() {
    AndroidNativeHost host({
        .submit = [](auto) {},
        .measure = [](auto, auto, auto, auto) { return ShapedText{}; },
    });
    ViewHirUnit hir;
    auto& nodes = hir.templates.emplace_back(ViewTemplate{1, {}}).nodes;
    nodes.resize(1);
    nodes[0].structural_slot_id = 1;
    hir.callback_imports.push_back({1, 101, CallbackRole::AgentActionEntry, true, "set_value"});
    hir.agent_descriptors = {{
        .template_id = 1, .structural_slot_id = 1, .component_kind = "PasswordInput",
        .label = "Access token", .policy_kind = AgentPolicy::Secret,
        .origin = AgentValueOrigin::Sensitive,
        .actions = {{"set_value", 0, {CodecId::GermanString24}}},
    }};
    const auto view = serialize_view_hir_json(hir);
    AndroidAgentBridge bridge(view, generate_view_hir_agent_sidecar(view), &host);
    const auto literal = [](std::string value) {
        return Literal{CodecId::GermanString24, 0, std::move(value)};
    };
    AgentState secret{.value = literal("old-secret"), .is_set = true};
    size_t writes = 0;
    bridge.mount({.template_id = 1, .structural_slot_id = 1,
        .read = [&] { return secret; },
        .dispatch = [&](const AgentInvocation& call, auto) {
            ++writes;
            secret.value = call.args.front();
            ++secret.version;
            return AgentDispatch{.committed = true};
        }});

    host.set_human_editing(true);
    const auto blocked = JsonReader(bridge.act(
        R"({"steps":[{"ref":"Access token","action":"set_value","args":["new-secret"]}]})")).read();
    check(!blocked.at("ok").flag() && blocked.at("failed_step").at("code").text() == "human_editing");
    check(blocked.at("steps").items().empty() && writes == 0);
    check(bridge.snapshot().find("old-secret") == std::string::npos);

    host.set_human_editing(false);
    const auto allowed = JsonReader(bridge.act(
        R"({"steps":[{"ref":"Access token","action":"set_value","args":["new-secret"]}]})")).read();
    check(allowed.at("ok").flag() && writes == 1);
    check(bridge.snapshot().find("new-secret") == std::string::npos &&
          bridge.snapshot().find("[redacted]") != std::string::npos);
}

void expired_host_denies_agent_requests() {
    ViewHirUnit hir;
    auto& nodes = hir.templates.emplace_back(ViewTemplate{1, {}}).nodes;
    nodes.resize(1);
    nodes[0].structural_slot_id = 1;
    hir.callback_imports.push_back({1, 101, CallbackRole::AgentActionEntry, true, "set_value"});
    hir.agent_descriptors = {{
        .template_id = 1, .structural_slot_id = 1, .component_kind = "Input",
        .label = "Project name", .origin = AgentValueOrigin::Public,
        .actions = {{"set_value", 0, {CodecId::GermanString24}}},
    }};
    const auto view = serialize_view_hir_json(hir);
    auto host = std::make_unique<AndroidNativeHost>(AndroidHostPlatform{
        .submit = [](auto) {},
        .measure = [](auto, auto, auto, auto) { return ShapedText{}; },
    });
    AndroidAgentBridge bridge(view, generate_view_hir_agent_sidecar(view), host.get());
    const auto literal = [](std::string value) {
        return Literal{CodecId::GermanString24, 0, std::move(value)};
    };
    AgentState project{.value = literal("Original")};
    size_t writes = 0;
    bridge.mount({.template_id = 1, .structural_slot_id = 1,
        .read = [&] { return project; },
        .dispatch = [&](const AgentInvocation&, auto) {
            ++writes;
            return AgentDispatch{.committed = true};
        }});
    host.reset();

    const auto denied = JsonReader(bridge.act(
        R"({"steps":[{"ref":"Project name","action":"set_value","args":["New"]}]})")).read();
    check(!denied.at("ok").flag() && denied.at("failed_step").at("code").text() == "human_editing");
    check(denied.at("steps").items().empty() && writes == 0);
}

} // namespace

void text_spans_and_scene_core_hit_test() {
    std::vector<std::vector<std::byte>> frames;
    AndroidNativeHost host({
        .submit = [&](auto bytes) { frames.emplace_back(bytes.begin(), bytes.end()); },
        .measure = [](auto, auto, auto, auto) { return ShapedText{60, 18, 1}; },
    });
    LayoutPipeline layout({200, 120});
    const auto root = layout.create_node(kNoNode, {.primitive = PrimitiveKind::View});
    NodeSpec label{.primitive = PrimitiveKind::Text, .role = Role::Text, .text = "fn main()"};
    label.style.width = 120;
    label.style.height = 24;
    const auto text_id = layout.create_node(root, label);
    const std::array<TextSpanRun, 2> spans{{
        {0, 2, 0x3b82f6ff, 0, 0},
        {3, 7, 0, 0xe9ddffff, 1},
    }};
    layout.set_text_spans(text_id, spans);
    const auto batch = layout.commit();
    host.apply(batch);

    check(host.node_count() == 2);
    const auto stored = host.text_spans_of(text_id);
    check(stored.size() == 2 && stored[0] == spans[0] && stored[1] == spans[1]);
    check(host.hit_test({200, 120}, 10.0f, 10.0f) == text_id);

    FrameArena delta;
    KovaMountOp span_op{.opcode = KOVA_MOUNT_SET_TEXT_SPANS, .node_id = text_id};
    const std::array<TextSpanRun, 1> single_span{{{0, 2, 0xff0000ff, 0x00ff00ff, 1}}};
    span_op.payload.text_spans = delta.copy_text_spans(single_span);
    delta.push(span_op);
    host.apply(delta.seal());
    Reader reader(std::span(frames.back()).subspan(16));
    reader.command(AndroidMountOpcode::TextSpans, text_id);
    check(reader.take<uint32_t>() == 1);
    check(reader.take<TextSpanRun>() == single_span[0]);
    check(reader.empty());
    check(host.text_spans_of(text_id).size() == 1);
}

int main() try {
    mount_frames();
    text_spans_and_scene_core_hit_test();
    agent_bridge();
    human_editing_blocks_secret_dispatch();
    expired_host_denies_agent_requests();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
