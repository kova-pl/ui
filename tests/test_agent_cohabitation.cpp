#include "kova/common/json.hpp"
#include "kova/obs/mcp_bridge.hpp"
#include "kova/ui/sim_window.hpp"

#include <algorithm>
#include <future>
#include <iostream>
#include <source_location>
#include <sstream>
#include <stdexcept>
#include <thread>

using namespace kova::ui;
using namespace kova::view_backend;
using kova::common::JsonReader;

namespace {

void check(bool pass, std::source_location where = std::source_location::current()) {
    if (!pass) throw std::runtime_error(std::string(where.function_name()) + ':' + std::to_string(where.line()));
}

struct Reply {
    explicit Reply(std::string message) : wire(std::move(message)), json(JsonReader(wire).read()) {}
    Reply(const Reply&) = delete;
    Reply& operator=(const Reply&) = delete;

    std::string wire;
    kova::common::Json json;
};

struct Fixture {
    ViewHirUnit hir;

    Fixture() { hir.templates.push_back({1, {}}); }

    uint32_t add(std::string kind, std::string label, uint32_t parent = 0) {
        auto& nodes = hir.templates.front().nodes;
        const auto index = uint32_t(nodes.size());
        if (parent) nodes[parent - 1].children.push_back({ChildKind::Node, index});
        nodes.emplace_back().structural_slot_id = index + 1;
        hir.agent_descriptors.push_back({.template_id = 1, .structural_slot_id = index + 1,
            .component_kind = std::move(kind), .label = std::move(label), .origin = AgentValueOrigin::Public});
        return index + 1;
    }

    void action(uint32_t slot, std::string name, std::vector<CodecId> args = {}) {
        const auto index = uint32_t(hir.callback_imports.size());
        hir.callback_imports.push_back({index + 1, index + 101, CallbackRole::AgentActionEntry, true, name});
        hir.agent_descriptors[slot - 1].actions.push_back({std::move(name), index, std::move(args)});
    }

    void attach(SimWindow& sim, AgentHost host = {}) const {
        const auto trusted = serialize_view_hir_json(hir);
        sim.attach_agent(trusted, generate_view_hir_agent_sidecar(trusted), std::move(host));
    }
};

void surgical_undo() {
    Fixture fixture;
    const auto slot = fixture.add("Slider", "Zoom");
    fixture.action(slot, "set_value", {CodecId::U32});
    SimWindow sim({640, 480});
    fixture.attach(sim);
    AgentState state{.value = Literal{CodecId::U32, 1}};
    std::vector<uint64_t> turns;
    const auto handle = sim.mount_agent({.template_id = 1, .structural_slot_id = slot,
        .read = [&] { return state; },
        .dispatch = [&](const AgentInvocation& call, std::stop_token) {
            state.value = call.args.front();
            ++state.version;
            turns.push_back(call.change.turn_id);
            return AgentDispatch{.committed = true};
        }});
    const auto set = [&](unsigned value) {
        const Reply reply(sim.act(R"({"steps":[{"ref":"Zoom","action":"set_value","args":[)" +
                                 std::to_string(value) + "]}]}"));
        check(reply.json.at("ok").flag());
    };
    const auto human = [&](ChangeSource source, unsigned value) {
        const auto previous = state.value;
        state.value = Literal{CodecId::U32, value};
        ++state.version;
        sim.record_agent_change(handle, previous, state.value, {source, ChangeReason::InputChange});
    };

    set(2);
    human(ChangeSource::Mouse, 3);
    set(4);
    human(ChangeSource::Keyboard, 5);
    set(6);
    human(ChangeSource::Human, 7);
    set(8);
    const Reply undone(sim.undo_source(UndoSource::Agent));
    check(state.value->bits == 7 && undone.json.at("reverted_entry_ids").items().size() == 4);
    check(undone.json.at("turn_id").number<uint64_t>() == 5);
    set(9);
    const Reply repeated(sim.undo_source(UndoSource::Agent));
    check(state.value->bits == 7 && repeated.json.at("reverted_entry_ids").items().size() == 1);
    check(turns == std::vector<uint64_t>{1, 2, 3, 4, 5, 6, 7});
    const Reply history(sim.history());
    for (const auto index : {1, 3, 5}) check(!history.json.items()[index].at("reverted").flag());
}

void ghost_preview() {
    Fixture fixture;
    const auto slot = fixture.add("Input", "Project name");
    fixture.action(slot, "set_value", {CodecId::GermanString24});
    auto& descriptor = fixture.hir.agent_descriptors.front();
    descriptor.policy_kind = AgentPolicy::Confirm;
    descriptor.confirmation_prompt = "Rename project?";

    SimWindow sim({640, 480});
    const auto input = sim.create_node(kNoNode,
        {.primitive = PrimitiveKind::Input, .role = Role::TextBox, .name = "Project name"});
    const auto human_target = sim.create_node(input,
        {.primitive = PrimitiveKind::Input, .role = Role::TextBox, .name = "Human editor"});
    (void)sim.commit();
    // The host owns the human focus channel and the composing input.
    NodeId human_focus = human_target;
    std::string composition = "draft";
    sim.on(human_target, EventKind::Input, [&](auto&, const auto& event) { composition += event.text; });
    const auto focus_before = sim.accessibility_tree_json();
    const auto mount_ops = sim.last_commit_mount_ops();
    const auto anchor = sim.layout().node(input).hitbox.rect;
    AgentState state{.value = Literal{CodecId::GermanString24, 0, "old"}};
    size_t publications = 0;
    size_t removals = 0;
    size_t approvals = 0;
    bool valid_preview = false;
    bool received_cancel = false;
    bool cancel_next = true;
    fixture.attach(sim, {
        .allow = [&](const AgentInvocation&, std::string_view, AgentHost::Time, std::stop_token token) {
            ++approvals;
            if (cancel_next) {
                received_cancel = sim.cancel_ghost_preview() && token.stop_requested();
                return AgentDecision::Allow;
            }
            sim.input_text(human_focus, "!");
            return AgentDecision::Allow;
        },
        .ghost_preview_changed = [&](const std::optional<GhostPreviewOverlay>& overlay) {
            if (!overlay) {
                ++removals;
                return;
            }
            ++publications;
            const auto current = sim.ghost_preview();
            valid_preview = current && current->target == overlay->target && overlay->anchor_node == input &&
                overlay->anchor_rect == anchor && overlay->non_focus_stealing &&
                overlay->action_label == "set_value" && overlay->prompt == "Rename project?" &&
                overlay->previous_value && overlay->previous_value->text == "old" &&
                overlay->proposed_value && overlay->proposed_value->text == "new" &&
                human_focus == human_target && sim.accessibility_tree_json() == focus_before &&
                sim.last_commit_mount_ops() == mount_ops;
        }});
    sim.mount_agent({.template_id = 1, .structural_slot_id = slot, .read = [&] { return state; },
        .dispatch = [&](const AgentInvocation& call, std::stop_token) {
            state.value = call.args.front();
            ++state.version;
            return AgentDispatch{.committed = true};
        },
        .preview_node = input});

    constexpr auto request = R"({"steps":[{"ref":"Project name","action":"set_value","args":["new"]}]})";
    const Reply cancelled(sim.act(request));
    check(cancelled.json.at("failed_step").at("code").text() == "cancelled");
    check(valid_preview && received_cancel && state.value->text == "old" && !sim.ghost_preview());
    cancel_next = false;
    const Reply allowed(sim.act(request));
    check(allowed.json.at("ok").flag() && state.value->text == "new");
    check(valid_preview && publications == 2 && removals == 2 && approvals == 2 && !sim.ghost_preview());
    check(human_focus == human_target && composition == "draft!");
}

void focus_scoped_commands() {
    Fixture fixture;
    const auto global = fixture.add("Button", "Save workspace");
    const auto editor = fixture.add("Button", "Save editor");
    fixture.action(global, "press");
    fixture.action(editor, "press");
    SimWindow sim({640, 480});
    CommandState editor_state;
    bool disable_on_approval = false;
    size_t approvals = 0;
    std::vector<std::pair<uint32_t, ChangeSource>> calls;
    fixture.attach(sim, {.allow = [&](const AgentInvocation&, std::string_view prompt, auto, auto) {
        ++approvals;
        if (disable_on_approval) editor_state.enabled = false;
        return prompt == "Save editor changes?" ? AgentDecision::Allow : AgentDecision::Deny;
    }});
    auto mount = [&](uint32_t slot, CommandSpec spec) {
        spec.invoke = [&, slot](const ChangeMeta& change) {
            calls.emplace_back(slot, change.source);
            return true;
        };
        return sim.mount_agent({.template_id = 1, .structural_slot_id = slot,
            .dispatch = [&, slot](const AgentInvocation& call, std::stop_token) {
                calls.emplace_back(slot, call.change.source);
                return AgentDispatch{.committed = true};
            },
            .commands = {{"press", std::move(spec)}}});
    };
    mount(global, {.id = "save.workspace", .label = "Save workspace", .shortcut = "Cmd+S"});
    const auto editor_handle = mount(editor, {.id = "save.editor", .label = "Save editor", .shortcut = "Cmd+S",
        .scope = 7, .read = [&] { return editor_state; }});
    auto& bridge = sim.agent();
    auto& registry = bridge.command_registry();
    check(registry.dispatch_shortcut("CMD+S") && calls.back() == std::pair{global, ChangeSource::Shortcut});
    check(registry.search("editor").empty());
    const std::array<CommandScope, 2> path{3, 7};
    registry.set_focus_path(path);
    check(registry.dispatch_shortcut("Cmd+S") && calls.back() == std::pair{editor, ChangeSource::Shortcut});
    check(registry.dispatch_shortcut("Cmd+K") && registry.palette_open());
    const auto filtered = registry.search("EDITOR");
    check(filtered.size() == 1 && filtered.front().id == "save.editor");
    const auto registered_editor = filtered.front().registration;
    check(registry.invoke_palette(registered_editor) && !registry.palette_open());
    check(calls.back() == std::pair{editor, ChangeSource::Keyboard});

    const auto act = [&] {
        return Reply(sim.act(R"({"steps":[{"ref":"Save editor","action":"press","args":[]}]})"));
    };
    editor_state.enabled = false;
    check(registry.search("editor").empty() && registry.dispatch_shortcut("Cmd+S"));
    check(calls.back() == std::pair{global, ChangeSource::Shortcut});
    check(act().json.at("failed_step").at("code").text() == "command_unavailable");
    check(Reply(bridge.commands("editor")).json.at("commands").items().empty());
    editor_state = {.policy = AgentPolicy::Hidden};
    check(Reply(bridge.commands("editor")).json.at("commands").items().empty());
    check(act().json.at("failed_step").at("code").text() == "target_not_found");
    check(registry.search("editor").size() == 1);

    editor_state = {.policy = AgentPolicy::Confirm, .confirmation_prompt = "Save editor changes?"};
    const Reply discovered(bridge.commands("editor"));
    const auto& matches = discovered.json.at("commands").items();
    check(matches.size() == 1 && matches.front().at("action").text() == "press" &&
          matches.front().at("policy_kind").text() == "Confirm");
    check(act().json.at("ok").flag() && approvals == 1 && calls.back() == std::pair{editor, ChangeSource::Agent});
    const auto previous_calls = calls.size();
    disable_on_approval = true;
    check(act().json.at("failed_step").at("code").text() == "command_unavailable" && calls.size() == previous_calls);
    check(sim.unmount_agent(editor_handle) && !registry.active(registered_editor));
}

void shortcut_focus_stays_current_through_entry() {
    for (const size_t blocked_read : {1, 2}) {
        CommandRegistry registry;
        size_t reads = 0, calls = 0;
        std::promise<void> reading, release_read, changing_focus;
        auto entered = reading.get_future();
        auto released = release_read.get_future();
        auto changing = changing_focus.get_future();
        const auto registration = registry.add({.id = "save.scoped", .label = "Save in scope",
            .shortcut = "Cmd+S", .scope = 7,
            .read = [&] {
                if (++reads == blocked_read) {
                    reading.set_value();
                    released.wait();
                }
                return CommandState{};
            },
            .invoke = [&](const ChangeMeta& change) {
                check(change.source == ChangeSource::Shortcut);
                ++calls;
                return true;
            }});
        const std::array<CommandScope, 1> path{7};
        registry.set_focus_path(path);
        auto shortcut = std::async(std::launch::async, [&] { return registry.dispatch_shortcut("Cmd+S"); });
        entered.wait();
        auto focus = std::async(std::launch::async, [&] {
            changing_focus.set_value();
            registry.set_focus_path({});
        });
        changing.wait();
        const auto focus_status = focus.wait_for(std::chrono::milliseconds(100));
        release_read.set_value();
        focus.get();
        check(focus_status == std::future_status::timeout);
        check(shortcut.get() && calls == 1 && !registry.active(registration));
    }
}

void command_scope_is_rechecked_at_dispatch() {
    Fixture fixture;
    const auto slot = fixture.add("Button", "Save after validation");
    fixture.action(slot, "press");
    SimWindow sim({640, 480});
    fixture.attach(sim);
    CommandState state;
    bool lose_scope = false;
    size_t calls = 0;
    AgentBridge* bridge = nullptr;
    sim.mount_agent({.template_id = 1, .structural_slot_id = slot,
        .validate = [&](const AgentInvocation&) -> std::optional<std::string> {
            if (lose_scope) bridge->command_registry().set_focus_path({});
            return {};
        },
        .dispatch = [&](const AgentInvocation&, std::stop_token) {
            ++calls;
            return AgentDispatch{.committed = true};
        },
        .commands = {{"press", {.id = "save.after_validation", .label = "Save after validation",
            .scope = 7, .read = [&] { return state; },
            .invoke = [](const ChangeMeta&) { return true; }}}}});
    bridge = &sim.agent();
    const std::array<CommandScope, 1> path{7};
    bridge->command_registry().set_focus_path(path);
    const auto act = [&] {
        return Reply(sim.act(R"({"steps":[{"ref":"Save after validation","action":"press","args":[]}]})"));
    };
    check(act().json.at("ok").flag() && calls == 1);
    lose_scope = true;
    const Reply blocked(act());
    check(blocked.json.at("failed_step").at("code").text() == "command_unavailable" && calls == 1);
}

void command_entry_on_ui_thread() {
    Fixture fixture;
    const auto slot = fixture.add("Button", "Save on UI");
    fixture.action(slot, "press");
    using UiTask = std::packaged_task<void()>;
    std::promise<UiTask> queued;
    std::promise<void> waiting_for_commit;
    std::promise<AgentDispatch> commit;
    auto committed = commit.get_future();
    const auto ui_thread = std::this_thread::get_id();
    SimWindow sim({640, 480});
    fixture.attach(sim, {.dispatch_to_ui = [&](const std::function<void()>& entry) {
        UiTask task(entry);
        auto entered = task.get_future();
        queued.set_value(std::move(task));
        entered.get();
    }});
    auto& registry = sim.agent().command_registry();
    const std::array<CommandScope, 1> path{7};
    CommandState state;
    size_t ui_policy_reads = 0, calls = 0;
    sim.mount_agent({.template_id = 1, .structural_slot_id = slot,
        .dispatch = [&](const AgentInvocation&, std::stop_token) {
            check(std::this_thread::get_id() == ui_thread);
            ++calls;
            return AgentDispatch{.await_commit = [&] {
                check(std::this_thread::get_id() != ui_thread);
                waiting_for_commit.set_value();
                return committed.get();
            }};
        },
        .commands = {{"press", {.id = "save.on_ui", .label = "Save on UI", .scope = 7,
            .read = [&] {
                if (std::this_thread::get_id() == ui_thread) ++ui_policy_reads;
                return state;
            },
            .invoke = [](const ChangeMeta&) { return true; }}}}});

    const auto start = [&] {
        registry.set_focus_path(path);
        queued = std::promise<UiTask>();
        return std::async(std::launch::async, [&] {
            return sim.act(R"({"steps":[{"ref":"Save on UI","action":"press","args":[]}]})");
        });
    };
    auto result = start();
    auto entry = queued.get_future().get();
    registry.set_focus_path({});
    entry();
    check(Reply(result.get()).json.at("failed_step").at("code").text() == "command_unavailable");
    check(calls == 0 && ui_policy_reads == 0);

    result = start();
    entry = queued.get_future().get();
    state.policy = AgentPolicy::Deny;
    entry();
    check(Reply(result.get()).json.at("failed_step").at("code").text() == "policy_denied");
    check(calls == 0 && ui_policy_reads == 1);

    state.policy = AgentPolicy::Allow;
    result = start();
    queued.get_future().get()();
    waiting_for_commit.get_future().get();
    registry.set_focus_path({});
    commit.set_value({.committed = true});
    check(Reply(result.get()).json.at("ok").flag() && calls == 1 && ui_policy_reads == 2);
}

void live_confirm_command_guards_expect() {
    Fixture fixture;
    const auto toggle = fixture.add("Toggle", "Read protected setting");
    fixture.action(toggle, "expect", {CodecId::Bool});
    const auto restrict = fixture.add("Button", "Require confirmation");
    fixture.action(restrict, "press");
    SimWindow sim({640, 480});
    CommandState command;
    bool authorized = false;
    size_t checks = 0, prompts = 0;
    fixture.attach(sim, {
        .allow = [&](const AgentInvocation&, std::string_view, AgentHost::Time, std::stop_token) {
            ++prompts;
            return AgentDecision::Allow;
        },
        .authorize_expect = [&](const AgentInvocation& call) {
            check(call.action == "expect" && call.args.size() == 1 && call.args.front().bits == 1);
            ++checks;
            return authorized;
        },
    });
    sim.mount_agent({.template_id = 1, .structural_slot_id = toggle,
        .read = [] { return AgentState{.value = Literal{CodecId::Bool, 1, {}}}; },
        .value_codec = CodecId::Bool,
        .commands = {{"expect", {.id = "read.setting", .label = "Read protected setting",
            .read = [&] { return command; }, .invoke = [](const ChangeMeta&) { return true; }}}}});
    sim.mount_agent({.template_id = 1, .structural_slot_id = restrict,
        .dispatch = [&](const AgentInvocation&, std::stop_token) {
            command.policy = AgentPolicy::Confirm;
            return AgentDispatch{.committed = true};
        }});

    const Reply denied(sim.act(R"({"steps":[
        {"ref":"Require confirmation","action":"press","args":[]},
        {"ref":"Read protected setting","action":"expect","args":[true]}]})"));
    check(denied.json.at("failed_step").at("index").number<size_t>() == 1);
    check(denied.json.at("failed_step").at("code").text() == "policy_denied");
    check(checks == 1 && prompts == 0);

    authorized = true;
    const Reply allowed(sim.act(R"({"steps":[{"ref":"Read protected setting","action":"expect","args":[true]}]})"));
    check(allowed.json.at("ok").flag() && !allowed.json.at("steps").items().front().at("committed").flag());
    check(checks == 2 && prompts == 0);
}

void offscreen_virtual_query() {
    Fixture fixture;
    const auto list_slot = fixture.add("VirtualList", "Directory");
    fixture.hir.agent_descriptors[list_slot - 1].agent_flags = FLAG_VIRTUAL_SOURCE;
    const auto row_slot = fixture.add("Text", "Directory row", list_slot);
    SimWindow sim({640, 480});
    fixture.attach(sim);
    const auto list = sim.create_node(kNoNode, {.primitive = PrimitiveKind::VirtualList});
    const auto editor = sim.create_node(list, {.primitive = PrimitiveKind::Input, .text = "Draft"});
    NodeId human_focus = editor;
    size_t scrolls = 0;
    sim.on(list, EventKind::Scroll, [&](auto&, const auto&) { ++scrolls; });
    sim.scroll_node(list, 0, 32);
    const auto scroll_before = sim.layout().node(list).style.composite.scroll_y;
    const auto mount_ops = sim.last_commit_mount_ops();
    size_t rows_read = 0;
    sim.mount_agent({.template_id = 1, .structural_slot_id = list_slot,
        .virtual_source = VirtualDataSource{
            .row_count = [] { return 100000; },
            .row_at = [&](size_t index) {
                check(index >= 99925 && index < 100000);
                ++rows_read;
                return AgentVirtualRow{1, row_slot, "Row " + std::to_string(index), {}};
            }}});
    const Reply first(sim.query(R"({"within":"Directory","from":99925,"text":"99969"})"));
    const auto& entries = first.json.at("entries").items();
    check(entries.size() == 1 && entries.front().at("label").text() == "Row 99969");
    check(entries.front().at("off_page").flag() && entries.front().at("ref").source.empty());
    check(first.json.at("from").number<size_t>() == 99975 && rows_read == 50);
    const Reply last(sim.query(R"({"within":"Directory","from":99975})"));
    check(last.json.at("entries").items().size() == 25 && last.json.at("from").source.empty());
    check(rows_read == 75 && scrolls == 1 && sim.layout().node(list).style.composite.scroll_y == scroll_before);
    check(human_focus == editor && sim.layout().node(editor).text == "Draft" &&
          sim.last_commit_mount_ops() == mount_ops);
}

void closed_probes() {
    Fixture fixture;
    const auto disclosure = fixture.add("Disclosure", "Advanced");
    const auto tabs = fixture.add("Tabs", "Account tabs", disclosure);
    const auto select = fixture.add("Select", "Credential options", tabs);
    for (const auto slot : {disclosure, tabs, select})
        fixture.hir.agent_descriptors[slot - 1].agent_flags = FLAG_REVEALS_CHILDREN;
    const auto secret = fixture.add("Input", "Credential", select);
    fixture.hir.agent_descriptors[secret - 1].origin = AgentValueOrigin::Sensitive;
    const auto hidden = fixture.add("Input", "Disabled secret", select);
    fixture.hir.agent_descriptors[hidden - 1].policy_kind = AgentPolicy::Hidden;
    const auto first = fixture.add("Text", "Recovery option", select);
    const auto second = fixture.add("Text", "Replacement option", select);
    const auto fourth = fixture.add("Text", "Beyond sample", select);

    SimWindow sim({640, 480});
    std::array<bool, 3> open{};
    std::array<AgentHandle, 3> handles{};
    size_t approvals = 0;
    size_t hidden_reads = 0;
    bool permit = false;
    fixture.attach(sim, {.allow = [&](const AgentInvocation& call, auto, auto, auto) {
        check(call.reveal && call.change.turn_id > 0);
        ++approvals;
        return permit ? AgentDecision::Allow : AgentDecision::Deny;
    }});
    const auto mount_panel = [&](uint32_t slot, size_t index, std::optional<AgentHandle> parent,
                                 std::function<void()> on_open) {
        handles[index] = sim.mount_agent({.template_id = 1, .structural_slot_id = slot, .parent = parent,
            .read = [&, index] { return AgentState{.is_open = open[index]}; },
            .disclose = [&, index, on_open = std::move(on_open)](const AgentInvocation&) {
                open[index] = true;
                if (on_open) on_open();
                return [&, index] { open[index] = false; };
            }});
    };
    mount_panel(disclosure, 0, {}, {});
    mount_panel(tabs, 1, handles[0], {});
    std::vector<AgentHandle> transient;
    handles[2] = sim.mount_agent({.template_id = 1, .structural_slot_id = select, .parent = handles[1],
        .read = [&] { return AgentState{.is_open = open[2]}; },
        .disclose = [&](const AgentInvocation&) {
            open[2] = true;
            transient.push_back(sim.mount_agent({.template_id = 1, .structural_slot_id = secret, .parent = handles[2],
                .read = [] { return AgentState{.value = Literal{CodecId::GermanString24, 0, "private-value"},
                    .is_set = true, .error = "private-error"}; }}));
            transient.push_back(sim.mount_agent({.template_id = 1, .structural_slot_id = hidden, .parent = handles[2],
                .read = [&] { ++hidden_reads; return AgentState{}; }}));
            for (const auto slot : {first, second, fourth})
                transient.push_back(sim.mount_agent({.template_id = 1, .structural_slot_id = slot, .parent = handles[2]}));
            return [&] {
                for (const auto child : transient) (void)sim.unmount_agent(child);
                transient.clear();
                open[2] = false;
            };
        }});
    constexpr auto probe = R"({"within":"Credential options","probe_closed":true})";
    const Reply denied(sim.query(probe));
    check(denied.json.at("code").text() == "approval_denied" && approvals == 1);
    check(open == std::array<bool, 3>{});
    permit = true;
    const Reply result(sim.query(probe));
    check(approvals == 4 && open == std::array<bool, 3>{} && transient.empty());
    const auto& entries = result.json.at("entries").items();
    check(entries.size() == 4 && entries[1].at("label").text() == "Credential");
    check(entries[1].at("value").text() == "[redacted]" && entries[1].at("error").text() == "[redacted]");
    check(entries[1].at("filled").flag() && entries[1].at("ref").source.empty() && entries[1].at("off_page").flag());
    check(hidden_reads == 0 && result.wire.find("private-") == std::string::npos &&
          result.wire.find("Beyond sample") == std::string::npos);
    const Reply filtered(sim.query(R"({"within":"Credential options","probe_closed":true,"text":"Beyond sample"})"));
    check(filtered.json.at("entries").items().empty() && open == std::array<bool, 3>{});
}

void mcp_roundtrip() {
    Fixture fixture;
    const auto slot = fixture.add("Button", "Save");
    fixture.action(slot, "press");
    SimWindow sim({640, 480});
    fixture.attach(sim);
    size_t presses = 0;
    sim.mount_agent({.template_id = 1, .structural_slot_id = slot,
        .dispatch = [&](const AgentInvocation& call, std::stop_token) {
            check(call.change.source == ChangeSource::Agent);
            ++presses;
            return AgentDispatch{.committed = true};
        },
        .commands = {{"press", {.id = "save", .label = "Save", .invoke = [](const ChangeMeta&) { return true; }}}}});
    bool authorized = true;
    kova::obs::McpBridge mcp(sim.agent(), [&](std::string_view) { return authorized; });
    std::istringstream requests(
        R"({"jsonrpc":"2.0","id":"init","method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})" "\n"
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})" "\n"
        R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})" "\n"
        R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"ui.snapshot"}})" "\n"
        R"({"jsonrpc":"2.0","id":4,"method":"ui.query","params":{"text":"Save"}})" "\n"
        R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"ui.commands","arguments":{"text":"save"}}})" "\n"
        R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"ui.act","arguments":{"steps":[{"ref":"Save","action":"press","args":[]}]}}})" "\n"
        R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"ui.act","arguments":{"steps":[{"ref":"Absent","action":"press","args":[]}]}}})" "\n");
    std::ostringstream wire;
    mcp.serve(requests, wire);
    std::istringstream replies(wire.str());
    std::vector<std::string> frames;
    for (std::string line; std::getline(replies, line);) frames.push_back(std::move(line));
    check(frames.size() == 7);
    const Reply init(frames[0]);
    check(init.json.at("id").text() == "init" &&
          init.json.at("result").at("protocolVersion").text() == "2025-11-25");
    const Reply listed(frames[1]);
    const auto& tools = listed.json.at("result").at("tools").items();
    check(tools.size() == 4 && tools[0].at("name").text() == "ui.snapshot" &&
          tools[2].at("annotations").at("consequentialHint").flag() &&
          tools[3].at("name").text() == "ui.commands");
    const Reply snapshot(frames[2]);
    const Reply snapshot_entries(snapshot.json.at("result").at("content").items().front().at("text").text());
    check(snapshot_entries.json.items().size() == 1 && snapshot_entries.json.items().front().at("label").text() == "Save");
    const Reply query(frames[3]);
    check(query.json.at("result").at("entries").items().size() == 1);
    const Reply commands(frames[4]);
    const auto& matches = commands.json.at("result").at("structuredContent").at("commands").items();
    check(matches.size() == 1 && matches.front().at("id").text() == "save");
    const Reply acted(frames[5]);
    check(acted.json.at("result").at("structuredContent").at("ok").flag() && presses == 1);
    const Reply failed(frames[6]);
    check(failed.json.at("result").at("isError").flag());
    const Reply malformed(mcp.handle("{").value());
    check(malformed.json.at("error").at("code").number<int>() == -32700);
    authorized = false;
    const Reply denied(mcp.handle(R"({"jsonrpc":"2.0","id":8,"method":"ui.snapshot"})").value());
    check(denied.json.at("error").at("code").number<int>() == -32001);
}

void kview_agent_section_roundtrip() {
    Fixture fixture;
    fixture.hir.target_abi_id = target_abi_id(8);
    const auto general = fixture.add("Section", "General");
    const auto input = fixture.add("Input", "Display name", general);
    const auto hidden = fixture.add("Input", "Private field", general);
    fixture.action(input, "set_value", {CodecId::GermanString24});
    fixture.hir.agent_descriptors[input - 1].section_chain = {"General"};
    fixture.hir.agent_descriptors[hidden - 1].policy_kind = AgentPolicy::Hidden;
    const ViewHostRegistry registry{.target_abi_id = fixture.hir.target_abi_id,
        .callback_imports = {{fixture.hir.callback_imports.front(), {CodecId::GermanString24}}}};
    const auto artifact = encode_kview_agent_artifact(fixture.hir, {.required_features = FEAT_AGENT_SCHEMA});
    AgentSidecar projection;
    const auto verified = verify_kview_module(artifact.view, registry, false, artifact.sidecar, projection);
    check(bool(verified) && verified.module->header().wire_minor == 1);
    const auto section = verified.module->section(SectionTag::AGNT);
    check(section && section->count == 3 && projection.nodes.size() == 3);
    check(artifact.sidecar.find("Private field") == std::string::npos &&
          projection.nodes[hidden - 1].descriptor.policy_kind == AgentPolicy::Hidden &&
          projection.nodes[hidden - 1].descriptor.label.empty());
    const auto table = read_kview_agents(*section);
    check(std::ranges::equal(table.policy_digest, projection.digests.policy) &&
          std::ranges::equal(table.schema_digest, projection.digests.schema));
    KviewCursor records(table.records);
    check(read_kview_agent(records).structural_slot_id == general);
    const auto input_record = read_kview_agent(records);
    check(input_record.structural_slot_id == input && input_record.action_count == 1);
    const auto hidden_record = read_kview_agent(records);
    check(hidden_record.structural_slot_id == hidden && hidden_record.label_prog_or_str == kNoIndex &&
          records.remaining() == 0);
    KviewCursor actions(section->bytes.subspan(input_record.action_table_offset));
    const auto action = read_kview_agent_action(actions);
    KviewCursor codecs(action.arg_codecs);
    check(action.callback_import == 0 && action.arg_count == 1 &&
          codecs.read<uint32_t>() == static_cast<uint32_t>(CodecId::GermanString24));

    AgentBridge bridge(artifact.view, registry, false, artifact.sidecar);
    const auto root = bridge.mount({.template_id = 1, .structural_slot_id = general});
    size_t hidden_reads = 0;
    bridge.mount({.template_id = 1, .structural_slot_id = hidden, .parent = root,
        .read = [&] { ++hidden_reads; return AgentState{}; }});
    AgentState state;
    bridge.mount({.template_id = 1, .structural_slot_id = input, .parent = root, .read = [&] { return state; },
        .dispatch = [&](const AgentInvocation& call, std::stop_token) {
            check(call.callback_import == 0);
            state.value = call.args.front();
            ++state.version;
            return AgentDispatch{.committed = true};
        }});
    const Reply changed(bridge.act(R"({"steps":[{"ref":"General > Display name","action":"set_value","args":["Kova"]}]})"));
    check(changed.json.at("ok").flag() && state.value->text == "Kova");
    const Reply snapshot(bridge.snapshot());
    check(snapshot.json.items().size() == 2 && hidden_reads == 0);

    auto tampered = artifact.view;
    tampered[section->offset + input_record.action_table_offset + 12] = static_cast<uint8_t>(CodecId::Bool);
    const auto rebound = serialize_agent_sidecar(projection.nodes,
        {reinterpret_cast<const char*>(tampered.data()), tampered.size()});
    const auto rejected = verify_kview_module(tampered, registry, false, rebound);
    check(!rejected && rejected.diagnostic.find("argument codec") != std::string::npos);

    const auto stripped = encode_kview_agent_artifact(fixture.hir, {.include_agent_schema = false});
    const auto plain = verify_kview_module(stripped.view, registry, false, stripped.sidecar, projection);
    check(bool(plain) && plain.module->header().wire_minor == 0 && projection.nodes.empty() &&
          !plain.module->section(SectionTag::AGNT));
}

} // namespace

int main() {
    try {
        surgical_undo();
        ghost_preview();
        focus_scoped_commands();
        shortcut_focus_stays_current_through_entry();
        command_scope_is_rechecked_at_dispatch();
        command_entry_on_ui_thread();
        live_confirm_command_guards_expect();
        offscreen_virtual_query();
        closed_probes();
        mcp_roundtrip();
        kview_agent_section_roundtrip();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
