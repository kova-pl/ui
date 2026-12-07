#include "kova/common/json.hpp"
#include "kova/ui_host/tui_host.hpp"
#include "kova_client.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <source_location>
#include <thread>

#ifdef KOVA_TUI_TEST_PTY
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif
#endif

namespace {

using namespace kova::ui;
using namespace kova::ui_host;
using namespace kova::view_backend;
using namespace kova::ui_tool;
using kova::common::JsonReader;
using namespace std::chrono_literals;

void check(bool condition, std::source_location at = std::source_location::current()) {
    if (condition) return;
    std::cerr << at.file_name() << ':' << at.line() << ": check failed\n";
    std::exit(EXIT_FAILURE);
}

NodeSpec box(float w, float h, Role role = Role::None, std::string text = {},
             PrimitiveKind primitive = PrimitiveKind::View) {
    return {.primitive = primitive, .style = {.width = w, .height = h}, .role = role,
            .text = std::move(text)};
}

ShapedText measure_terminal_text(std::string_view text, uint32_t font, float size, float width) {
    auto metrics = CellGrid::measure(text, font, size, width / 8.0f);
    metrics.w *= 8.0f;
    metrics.h *= 16.0f;
    return metrics;
}

void test_cells_and_ansi() {
    CellGrid grid(12, 5);
    const CellStyle border{CellColor::indexed(6), CellColor::indexed(0)};
    const CellStyle text{CellColor::rgb(0xff0000), CellColor::rgb(0x808080)};
    grid.box({0, 0, 12, 5}, grid.bounds(), border);
    grid.text({1, 1, 10, 3}, grid.bounds(), "é界👩‍💻🇨🇳\nA\x1b[32m\xc2\x9b", text);
    check(grid.at(0, 0).grapheme == "┌" && grid.at(11, 4).grapheme == "┘");
    check(grid.at(1, 1).grapheme == "é" && grid.at(1, 1).width == 1);
    check(grid.at(2, 1).grapheme == "界" && grid.at(3, 1).width == 0);
    check(grid.at(4, 1).grapheme == "👩‍💻" && grid.at(5, 1).width == 0);
    check(grid.at(6, 1).grapheme == "🇨🇳" && grid.at(7, 1).width == 0);
    check(grid.plain_text().find("A[32m") != std::string::npos);
    check(grid.plain_text().find('\x1b') == std::string::npos);
    check(CellGrid::measure("界a", 0, 14, 2) == ShapedText{2, 2, 2});
    check(CellGrid::measure("☀️1️⃣", 0, 14, 4) == ShapedText{4, 1, 1});
    grid.text({-1, 3, 12, 1}, {0, 3, 9, 1}, "界x", text);
    check(grid.at(0, 3).grapheme == "│" && grid.at(1, 3).grapheme == "x");
    grid.text({10, 3, 2, 1}, {0, 3, 11, 1}, "界", text);
    check(grid.at(10, 3).grapheme == " ");

    TuiAnsiEmitter ansi, rgb(TuiPalette::TrueColor);
    const auto first = ansi.emit(grid);
    check(first.starts_with("\x1b[0m\x1b[2J"));
    check(first.find(";38;5;196;48;5;244m") != std::string::npos);
    check(first.find(";38;5;6;48;5;0m") != std::string::npos);
    check(rgb.emit(grid).find(";38;2;255;0;0;48;2;128;128;128m") != std::string::npos);
    check(ansi.emit(grid).empty());
    grid.text({3, 1, 1, 1}, grid.bounds(), "x", text);
    check(grid.at(2, 1).grapheme == " " && grid.at(3, 1).width == 1);
    const auto changed = ansi.emit(grid);
    check(changed.starts_with("\x1b[2;3H") && changed.find(" x") != std::string::npos);
    check(changed.find("👩") == std::string::npos && changed.find("\x1b[2J") == std::string::npos);
    grid.scroll({1, 1, 10, 3}, 1);
    check(grid.at(1, 1).grapheme == "A" && grid.at(1, 2).grapheme == "x");
    grid.scroll({1, 1, 10, 3}, -1);
    check(grid.at(1, 1).grapheme == " " && grid.at(1, 2).grapheme == "A" &&
          grid.at(0, 1).grapheme == "│");
    check(ansi.emit(CellGrid(7, 2)).starts_with("\x1b[0m\x1b[2J"));
}

void test_parser() {
    TuiInputParser parser;
    check(parser.feed("\x1b[").empty() && !parser.escape_pending());
    const auto keys = parser.feed("A\x1b[1;5D\x1b[Z\t\r \x1bOB\x1b[3~\x1b[I\x1b[O");
    check(keys.size() == 10);
    check(keys[0].key == TuiKey::Up && keys[1].key == TuiKey::Left && keys[1].ctrl);
    check(keys[2].key == TuiKey::Tab && keys[2].shift && keys[3].key == TuiKey::Tab);
    check(keys[4].key == TuiKey::Enter && keys[5].key == TuiKey::Space && keys[6].key == TuiKey::Down);
    check(keys[7].key == TuiKey::Delete && keys[8].kind == TuiEventKind::FocusIn &&
          keys[9].kind == TuiEventKind::FocusOut);
    check(parser.feed("\xe7").empty() && parser.feed("\x95").empty());
    check(parser.feed("\x8c").front().text == "界");
    check(parser.feed("\x1b").empty() && parser.escape_pending());
    check(parser.flush().front().key == TuiKey::Escape);
    check(parser.feed("\x1b]0;ignored\x1b\\\x1bPignored\x1b\\").empty());
    const auto mouse = parser.feed("\x1b[<4;10;2M\x1b[<0;10;2m\x1b[<65;10;2M\x1b[M #!");
    check(mouse.size() == 4);
    check(mouse[0].kind == TuiEventKind::PointerDown && mouse[0].shift && mouse[0].button == 1 &&
          mouse[0].x == 9 && mouse[0].y == 1);
    check(mouse[1].kind == TuiEventKind::PointerUp && mouse[1].button == 1);
    check(mouse[2].kind == TuiEventKind::Wheel && mouse[2].scroll_y == 1);
    check(mouse[3].x == 2 && mouse[3].y == 0);
    check(parser.feed("\x1b[200~draft\r\n\t\x19\x1b[20").empty() && parser.in_paste());
    const auto pasted = parser.feed("1~\r");
    check(!parser.in_paste() && pasted.size() == 2 && pasted[0].kind == TuiEventKind::Paste &&
          pasted[0].text == "draft\n " && pasted[1].key == TuiKey::Enter);
    check(parser.feed("\x1b[200~incomplete").empty());
    check(parser.flush().empty() && !parser.in_paste());
}

void test_focus_and_scroll() {
    LayoutPipeline layout({30, 8}, 64, CellGrid::measure);
    const auto root = layout.create_node(0, box(30, 8));
    const auto trigger = layout.create_node(root, box(12, 1, Role::Button, "Open"));
    const auto edit = layout.create_node(root, box(12, 1, Role::TextBox, "", PrimitiveKind::Input));
    const auto scroll = layout.create_node(root, box(12, 2, Role::List, "", PrimitiveKind::Scroll));
    const auto first = layout.create_node(scroll, box(12, 1, Role::Option, "First"));
    const auto second = layout.create_node(scroll, box(12, 1, Role::Option, "Second"));
    const auto last = layout.create_node(scroll, box(12, 1, Role::Option, "Last"));
    (void)layout.commit();
    TuiNativeHost host(30, 8);
    host.present(layout);
    const auto initial = host.frame().plain_text();
    check(initial.find("Second") != std::string::npos && initial.find("Last") == std::string::npos);

    int activations = 0, dismissals = 0, commits = 0;
    NodeId modal = kNoNode;
    host.set_dispatch([&](NodeId node, TuiAction action, const TuiEvent& event, ChangeMeta change) {
        if (action == TuiAction::Activate) {
            check(node == trigger && (change.source == ChangeSource::Keyboard || change.source == ChangeSource::Mouse));
            ++activations;
            return true;
        }
        if (action == TuiAction::Dismiss) {
            check(node == modal);
            check(change.reason == ChangeReason::EscapeKey || change.reason == ChangeReason::OutsidePress);
            ++dismissals;
            layout.remove_node(modal);
            (void)layout.commit();
            host.present(layout);
            return true;
        }
        if (action == TuiAction::Text) {
            check(node == edit && event.text == "组字\n");
            ++commits;
            return true;
        }
        return false;
    });
    check(host.handle({.key = TuiKey::Tab}) && host.focused_node() == trigger);
    check(host.frame().at(0, 0).style.inverse);
    check(host.handle({.key = TuiKey::Space}) && host.handle({.key = TuiKey::Enter}));
    check(host.handle({.kind = TuiEventKind::PointerDown, .button = 1}) == false);
    check(host.handle({.kind = TuiEventKind::PointerUp, .button = 1}) && activations == 3);
    check(host.handle({.key = TuiKey::Tab}) && host.focused_node() == edit);
    check(host.handle({.kind = TuiEventKind::Paste, .text = "组字\n"}) && commits == 1);
    host.set_behavior(edit, {.read_only = true});
    check(!host.handle({.kind = TuiEventKind::Paste, .text = "组字\n"}));
    check(host.handle({.key = TuiKey::Tab}) && host.focused_node() == first);
    check(host.handle({.key = TuiKey::Down}) && host.focused_node() == second);
    check(host.handle({.key = TuiKey::Down}) && host.focused_node() == last);
    check(host.frame().plain_text().find("Last") != std::string::npos);
    check(host.handle({.kind = TuiEventKind::Wheel, .x = 0, .y = 2, .scroll_y = -1}));
    check(host.frame().plain_text().find("Last") == std::string::npos);
    check(host.handle({.key = TuiKey::Tab, .shift = true}) && host.focused_node() == second);
    layout.remove_node(second);
    (void)layout.commit();
    host.present(layout);
    check(host.focused_node() == last);
    check(host.focus(trigger));

    const auto open_dialog = [&] {
        auto dialog = box(18, 4, Role::Dialog, "", PrimitiveKind::Overlay);
        dialog.style.overlay_y = 1;
        dialog.style.paint.bg = 0x303030ff;
        modal = layout.create_node(root, std::move(dialog));
        const auto button = layout.create_node(modal, box(12, 1, Role::Button, "Dismiss"));
        (void)layout.commit();
        host.present(layout);
        check(host.focused_node() == button && !host.focus(trigger));
        check(host.handle({.key = TuiKey::Tab}) && host.focused_node() == button);
    };
    open_dialog();
    host.set_ime_composing(true);
    check(!host.handle({.key = TuiKey::Escape}) && dismissals == 0);
    host.set_ime_composing(false);
    check(host.handle({.key = TuiKey::Escape}) && dismissals == 1 && host.focused_node() == trigger);
    open_dialog();
    check(host.handle({.kind = TuiEventKind::PointerDown, .button = 1}));
    check(dismissals == 2 && host.focused_node() == trigger && activations == 3);
}

void test_terminal_intrinsic_insets() {
    LayoutPipeline layout({30 * 8.0f, 8 * 16.0f}, 64, measure_terminal_text, {8, 16});
    NodeSpec root_spec;
    root_spec.style.width = 30 * 8.0f;
    root_spec.style.height = 8 * 16.0f;
    root_spec.style.align = Align::Start;
    const auto root = layout.create_node(kNoNode, root_spec);
    NodeSpec label;
    label.primitive = PrimitiveKind::Text;
    label.text = "Bordered";
    label.style.border_width = 1;
    label.style.padding = Edges::all(4);
    const auto node = layout.create_node(root, label);
    (void)layout.commit();
    check(layout.node(node).bounds == Rect{0, 0, 96, 80});

    TuiNativeHost host(30, 8, {8, 16});
    host.present(layout);
    check(host.frame().plain_text().find("Bordered") != std::string::npos);
    check(host.frame().at(0, 0).grapheme == "┌");
}

std::string action(std::string_view name, std::string_view verb, std::string_view args = "[]") {
    return R"({"steps":[{"ref":")" + std::string(name) + R"(","action":")" + std::string(verb) +
           R"(","args":)" + std::string(args) + "}]}";
}

void test_agent_policy_and_overlay() {
    ViewHirUnit view;
    view.templates.push_back({1, {{.structural_slot_id = 1, .children = {{ChildKind::Node, 1},
                            {ChildKind::Node, 2}}}, {.structural_slot_id = 2}, {.structural_slot_id = 3}}});
    view.callback_imports = {
        {1, 1, CallbackRole::AgentActionEntry, true, "press"},
        {1, 2, CallbackRole::AgentActionEntry, true, "set_value"}
    };
    view.agent_descriptors = {
        {.template_id = 1, .structural_slot_id = 1, .component_kind = "section", .label = "Settings",
         .origin = AgentValueOrigin::Public, .agent_flags = FLAG_REVEALS_CHILDREN},
        {.template_id = 1, .structural_slot_id = 2, .component_kind = "button", .label = "Save",
         .policy_kind = AgentPolicy::Confirm, .confirmation_prompt = "Save changes?",
         .origin = AgentValueOrigin::Public, .actions = {{"press", 0, {}}}},
        {.template_id = 1, .structural_slot_id = 3, .component_kind = "input", .label = "Token",
         .value_domain = {AgentDomainKind::Text}, .policy_kind = AgentPolicy::Secret,
         .origin = AgentValueOrigin::Sensitive, .actions = {{"set_value", 1, {CodecId::GermanString24}}}}
    };
    const auto hir = serialize_view_hir_json(view);
    const auto sidecar = generate_view_hir_agent_sidecar(hir);
    LayoutPipeline layout({36, 8}, 64, CellGrid::measure);
    const auto root = layout.create_node(0, box(36, 8));
    const auto edit = layout.create_node(root, box(20, 1, Role::TextBox, "Human draft", PrimitiveKind::Input));
    const auto save = layout.create_node(root, box(20, 1, Role::Button, "Save"));
    (void)layout.commit();
    TuiNativeHost host(36, 8);
    host.present(layout);
    check(host.focus(edit));
    auto& bridge = host.install_agent_bridge(hir, sidecar, {.max_approval_age = 5s}, true);
    bool open = false;
    int reveals = 0, dispatches = 0;
    const auto section = bridge.mount({.template_id = 1, .structural_slot_id = 1,
        .read = [&] { return AgentState{.is_open = open}; },
        .disclose = [&](const AgentInvocation& invocation) {
            check(invocation.reveal && invocation.change.source == ChangeSource::Agent);
            open = true;
            ++reveals;
            return [&] { open = false; };
        }});
    host.mount_agent_node(save, {.template_id = 1, .structural_slot_id = 2, .parent = section,
        .dispatch = [&](const AgentInvocation& invocation, std::stop_token) {
            check(invocation.callback_import == 0 && invocation.change.source == ChangeSource::Agent);
            ++dispatches;
            return AgentDispatch{.committed = true};
        }});
    bridge.mount({.template_id = 1, .structural_slot_id = 3, .parent = section,
        .read = [] { return AgentState{.value = Literal{.codec_id = CodecId::GermanString24, .text = "private-token"}}; }});

    const auto approval = [&](bool allow) {
        std::string receipt;
        std::jthread worker([&](std::stop_token stop) { receipt = bridge.act(action("Save", "press"), stop); });
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        const auto wait_for = [&](std::string_view prompt) {
            while (host.confirmation() != prompt && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
            check(host.confirmation() == prompt);
        };
        wait_for("Open this section?");
        check(host.frame().plain_text().find("Open this section?") != std::string::npos);
        check(host.handle({.key = TuiKey::Text, .text = "y", .ctrl = true}));
        check(host.confirmation() == "Open this section?");
        host.acknowledge_frame();
        check(host.handle({.key = TuiKey::Text, .text = "y", .ctrl = true}));
        wait_for("Save changes?");
        // A queued repeated key cannot approve the next prompt before drawing.
        check(host.handle({.key = TuiKey::Text, .text = "y", .ctrl = true}));
        check(host.confirmation() == "Save changes?" && host.focused_node() == edit);
        check(host.frame().plain_text().find("Save changes?") != std::string::npos);
        // Building a complete frame is not enough; the renderer must acknowledge it.
        check(host.handle({.key = TuiKey::Text, .text = "y", .ctrl = true}));
        check(host.confirmation() == "Save changes?" && host.focused_node() == edit);
        host.acknowledge_frame();
        // A resize invalidates the acknowledgment until a new frame is presented.
        host.resize(40, 8);
        check(host.handle({.key = TuiKey::Text, .text = "y", .ctrl = true}));
        check(host.confirmation() == "Save changes?" && host.focused_node() == edit);
        check(host.frame().plain_text().find("Save changes?") != std::string::npos);
        host.acknowledge_frame();
        check(!host.handle({.kind = TuiEventKind::Paste, .text = "\x19"}));
        check(host.confirmation().has_value());
        check(host.handle({.key = TuiKey::Text, .text = allow ? "y" : "n", .ctrl = true}));
        worker.join();
        check(!host.confirmation() && host.focused_node() == edit);
        const auto response = JsonReader(receipt).read();
        check(response.at("ok").flag() == allow);
        if (!allow) check(response.at("failed_step").at("code").text() == "approval_denied");
    };
    approval(false);
    check(!open && reveals == 1 && dispatches == 0);
    approval(true);
    check(open && reveals == 2 && dispatches == 1);
    const auto snapshot = bridge.snapshot();
    const auto query = bridge.query(R"({"text":"token","kind":"input"})");
    check(snapshot.find("[redacted]") != std::string::npos && query.find("[redacted]") != std::string::npos);
    check(snapshot.find("private-token") == std::string::npos && query.find("private-token") == std::string::npos);
    check(snapshot.find("Ctrl-Y") == std::string::npos);

    TuiNativeHost clipped(8, 3);
    clipped.present(layout);
    auto& clipped_bridge = clipped.install_agent_bridge(hir, sidecar, {.max_approval_age = 5s}, true);
    const auto clipped_section = clipped_bridge.mount({.template_id = 1, .structural_slot_id = 1,
        .read = [] { return AgentState{.is_open = true}; }});
    clipped.mount_agent_node(save, {.template_id = 1, .structural_slot_id = 2, .parent = clipped_section,
        .dispatch = [](const AgentInvocation&, std::stop_token) { return AgentDispatch{.committed = true}; }});
    std::string clipped_receipt;
    std::jthread clipped_worker([&](std::stop_token stop) {
        clipped_receipt = clipped_bridge.act(action("Save", "press"), stop);
    });
    const auto clipped_deadline = std::chrono::steady_clock::now() + 2s;
    while (clipped.confirmation() != "Save changes?" && std::chrono::steady_clock::now() < clipped_deadline)
        std::this_thread::yield();
    check(clipped.confirmation() == "Save changes?");
    check(clipped.frame().plain_text().find("changes?") == std::string::npos);
    clipped.acknowledge_frame();
    check(clipped.handle({.key = TuiKey::Text, .text = "y", .ctrl = true}));
    check(clipped.confirmation() == "Save changes?");
    check(clipped.handle({.key = TuiKey::Text, .text = "n", .ctrl = true}));
    clipped_worker.join();
    check(JsonReader(clipped_receipt).read().at("failed_step").at("code").text() == "approval_denied");

    TuiNativeHost clocked(36, 8);
    clocked.present(layout);
    std::atomic<int64_t> fake_ms{0};
    auto& clocked_bridge = clocked.install_agent_bridge(hir, sidecar,
        {.monotonic_now = [&] { return AgentHost::Time{} + std::chrono::milliseconds(fake_ms.load()); },
         .max_approval_age = 2s}, true);
    const auto clocked_section = clocked_bridge.mount({.template_id = 1, .structural_slot_id = 1,
        .read = [] { return AgentState{.is_open = true}; }});
    clocked.mount_agent_node(save, {.template_id = 1, .structural_slot_id = 2, .parent = clocked_section,
        .dispatch = [](const AgentInvocation&, std::stop_token) { return AgentDispatch{.committed = true}; }});
    std::string clocked_receipt;
    std::jthread clocked_worker([&](std::stop_token stop) {
        clocked_receipt = clocked_bridge.act(action("Save", "press"), stop);
    });
    const auto clocked_deadline = std::chrono::steady_clock::now() + 2s;
    while (clocked.confirmation() != "Save changes?" && std::chrono::steady_clock::now() < clocked_deadline)
        std::this_thread::yield();
    check(clocked.confirmation() == "Save changes?");
    check(clocked.frame().plain_text().find("Save changes?") != std::string::npos);
    clocked.acknowledge_frame();
    check(clocked.handle({.key = TuiKey::Text, .text = "y", .ctrl = true}));
    clocked_worker.join();
    check(JsonReader(clocked_receipt).read().at("ok").flag());

    std::atomic<bool> expired = false;
    std::string expired_receipt;
    std::jthread expired_worker([&](std::stop_token stop) {
        expired_receipt = clocked_bridge.act(action("Save", "press"), stop);
        expired = true;
    });
    const auto expired_prompt_deadline = std::chrono::steady_clock::now() + 2s;
    while (clocked.confirmation() != "Save changes?" &&
           std::chrono::steady_clock::now() < expired_prompt_deadline)
        std::this_thread::yield();
    check(clocked.confirmation() == "Save changes?");
    fake_ms.store(3000);
    const auto expired_deadline = std::chrono::steady_clock::now() + 1s;
    while (!expired && std::chrono::steady_clock::now() < expired_deadline)
        std::this_thread::sleep_for(5ms);
    check(expired);
    expired_worker.join();
    check(!clocked.confirmation());
    check(JsonReader(expired_receipt).read().at("failed_step").at("code").text() == "approval_expired");

    layout.remove_node(save);
    (void)layout.commit();
    host.present(layout);
    const auto missing = bridge.act(action("Save", "press"));
    check(JsonReader(missing).read().at("failed_step").at("code").text() == "target_not_found");

    TuiNativeHost unattended(20, 5);
    auto& offline = unattended.install_agent_bridge(hir, sidecar);
    offline.mount({.template_id = 1, .structural_slot_id = 2});
    const auto denied = offline.act(action("Save", "press"));
    check(JsonReader(denied).read().at("failed_step").at("code").text() == "approval_denied");

    LayoutPipeline binding_layout({20, 5}, 64, CellGrid::measure);
    const auto binding_root = binding_layout.create_node(0, box(20, 5));
    const auto parent_node = binding_layout.create_node(binding_root, box(10, 1));
    const auto child_node = binding_layout.create_node(binding_root, box(10, 1));
    (void)binding_layout.commit();
    TuiNativeHost bindings(20, 5);
    bindings.present(binding_layout);
    auto& binding_bridge = bindings.install_agent_bridge(hir, sidecar);
    const auto parent_binding = bindings.mount_agent_node(parent_node,
        {.template_id = 1, .structural_slot_id = 1, .key = "parent",
         .read = [] { return AgentState{.is_open = true}; }});
    const auto child_binding = bindings.mount_agent_node(child_node,
        {.template_id = 1, .structural_slot_id = 2, .parent = parent_binding, .key = "child",
         .read = [] { return AgentState{.is_open = true}; }});
    binding_layout.remove_node(parent_node);
    (void)binding_layout.commit();
    bindings.present(binding_layout);
    check(!binding_bridge.is_live(parent_binding) && !binding_bridge.is_live(child_binding));
    std::optional<AgentHandle> remounted;
    try {
        remounted = bindings.mount_agent_node(child_node,
            {.template_id = 1, .structural_slot_id = 1, .key = "remounted",
             .read = [] { return AgentState{.is_open = true}; }});
    } catch (...) {}
    check(remounted.has_value());
}

#ifdef KOVA_TUI_TEST_PTY
void test_pty_renderer() {
    int terminal, process;
    winsize size{5, 20, 0, 0};
    check(openpty(&terminal, &process, nullptr, nullptr, &size) == 0);
    termios state{};
    check(tcgetattr(process, &state) == 0);
    cfmakeraw(&state);
    check(tcsetattr(process, TCSANOW, &state) == 0);
    const auto round_trip = [](int out, int in, std::string_view input) {
        check(write(out, input.data(), input.size()) == static_cast<ssize_t>(input.size()));
        std::string result;
        while (result.size() < input.size()) {
            pollfd ready{in, POLLIN, 0};
            check(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLIN));
            char buffer[256];
            const auto count = read(in, buffer, sizeof(buffer));
            check(count > 0);
            result.append(buffer, static_cast<size_t>(count));
        }
        return result;
    };
    TuiInputParser parser;
    check(parser.feed(round_trip(terminal, process, "\t\x1b[Z\x1b[<0;2;2M")).size() == 3);
    CellGrid grid(20, 5);
    grid.text(grid.bounds(), grid.bounds(), "Hello 界");
    TuiAnsiEmitter emitter;
    const auto frame = emitter.emit(grid);
    check(round_trip(process, terminal, frame) == frame);
    close(process);
    close(terminal);
}
void test_cli_pty(const std::filesystem::path& tool, const std::filesystem::path& view) {
    int master;
    winsize size{6, 30, 0, 0};
    const auto child = forkpty(&master, nullptr, nullptr, &size);
    check(child >= 0);
    if (!child) {
        execl(tool.c_str(), tool.c_str(), "run", "--target=tui", view.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    std::string output;
    const auto wait_for = [&](std::string_view expected) {
        const auto deadline = std::chrono::steady_clock::now() + 4s;
        while (output.find(expected) == std::string::npos && std::chrono::steady_clock::now() < deadline) {
            pollfd ready{master, POLLIN, 0};
            if (poll(&ready, 1, 100) <= 0) continue;
            char bytes[256];
            const auto count = read(master, bytes, sizeof(bytes));
            if (count <= 0) break;
            output.append(bytes, static_cast<size_t>(count));
        }
        check(output.find(expected) != std::string::npos);
    };
    const auto send = [&](std::string_view input) {
        check(write(master, input.data(), input.size()) == static_cast<ssize_t>(input.size()));
    };
    wait_for("Draft");
    check(output.find("\x1b[?2004h") != std::string::npos);
    check(output.find("\x1b[1;1HTerminal") != std::string::npos && output.find("view") != std::string::npos);
    output.clear();

    send("\t\x1b[200~界\x1b[201~");
    wait_for("\x1b[0;7mDraft界");
    output.clear();

    size.ws_col = 40;
    check(ioctl(master, TIOCSWINSZ, &size) == 0);
    wait_for("Draft界");
    check(output.find("\x1b[2J") != std::string::npos);
    send("\x04");
    wait_for("\x1b[?1049l");
    check(output.find("\x1b[?2004l") != std::string::npos &&
          output.find("\x1b[?25h") != std::string::npos);
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(master);
}
#endif

void test_cli(const std::filesystem::path& tool) {
    const ScratchDirectory scratch;
    const auto view_path = scratch.path() / "terminal.view.json";
    const auto events = scratch.path() / "events.bin";
    const auto label = [](std::string text) {
        return PropertyWrite{PropertyId::Text, DirtyTier::DIRTY_LAYOUT,
                             {CodecId::GermanString24, 0, std::move(text)}};
    };
    ViewHirUnit view;
    view.view_id = 42;
    view.fn_name = "terminal";
    view.module = "sample";
    view.target_abi_id = 65536 + sizeof(void*);
    view.templates = {{0, {
        {.structural_slot_id = 1, .children = {{ChildKind::Node, 1}, {ChildKind::Node, 2}}},
        {.structural_slot_id = 2, .primitive = PrimitiveKind::Text, .props = {label("Terminal view")}},
        {.structural_slot_id = 3, .primitive = PrimitiveKind::Input, .props = {label("Draft")}},
    }}};
    write_file(view_path, serialize_view_hir_json(view));
    write_file(events, "\t\x1b[200~👩‍💻界\x1b[201~\x7f\x04");
    const auto run = [&](std::string command, bool replay) {
        Arguments args{std::move(command), "--target=tui", view_path.string(), "--headless", "--size=30x6"};
        if (replay) args.push_back("--events=" + events.string());
        return run_process(tool, args);
    };
    const auto first = run("run", false);
    check(first.status == 0 && first.out.starts_with("Terminal view\nDraft\n"));
    const auto simulated = run("sim", true);
    check(simulated.status == 0 && simulated.out.starts_with("Terminal view\nDraft👩‍💻\n"));
    check(simulated.out.find('\x1b') == std::string::npos);
    check(run_process(tool, {"run", "--target=tui", view_path.string(), "--size=0x10"}).status == 2);
#ifdef KOVA_TUI_TEST_PTY
    test_cli_pty(tool, view_path);
#endif
}

void test_mount_batch_and_text_spans() {
    LayoutPipeline layout({20, 4});
    const auto root = layout.create_node(kNoNode, {
        .primitive = PrimitiveKind::Text,
        .style = {.width = 20, .height = 1, .paint = {.color = 0x112233ff}},
        .text = "let x = 1",
    });
    const std::array<TextSpanRun, 1> runs{{{0, 3, 0xff0000ff, 0x00ff00ff, 0}}};
    layout.set_text_spans(root, runs);
    const auto batch = layout.commit();

    TuiNativeHost host(20, 4);
    host.apply(batch);
    const auto grid = host.frame();
    check(grid.at(0, 0).grapheme == "l");
    check(grid.at(0, 0).style.fg == CellColor::rgb(0xff0000));
    check(grid.at(0, 0).style.bg == CellColor::rgb(0x00ff00));
    check(grid.at(4, 0).grapheme == "x");
    check(grid.at(4, 0).style.fg == CellColor::rgb(0x112233));
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2) {
        test_cli(argv[1]);
        return 0;
    }
    test_cells_and_ansi();
    test_parser();
    test_focus_and_scroll();
    test_terminal_intrinsic_insets();
    test_agent_policy_and_overlay();
    test_mount_batch_and_text_spans();
#ifdef KOVA_TUI_TEST_PTY
    test_pty_renderer();
#endif
}
