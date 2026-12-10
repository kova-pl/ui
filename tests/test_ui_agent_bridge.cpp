#include "kova/ui/agent_bridge.hpp"

#include "kova/common/json.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova_client.hpp"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <future>
#include <iostream>
#include <source_location>
#include <stdexcept>
#include <thread>

using namespace kova::ui;
using namespace kova::view_backend;
using kova::common::Json;
using kova::common::JsonReader;

namespace {

void check(bool pass, std::source_location where = std::source_location::current()) {
    if (!pass) throw std::runtime_error(std::string(where.function_name()) + ':' + std::to_string(where.line()));
}

struct Reply {
    explicit Reply(std::string message) : wire(std::move(message)), json(JsonReader(wire).read()) {}
    Reply(const Reply&) = delete;
    Reply& operator=(const Reply&) = delete;

    Json at(std::string_view key) const { return json.at(key); }
    Json::ArrayView items() const { return json.items(); }
    std::string code() const { return json.at("failed_step").at("code").text(); }

    std::string wire;
    Json json;
};

struct ViewFixture {
    static constexpr uint32_t root = 1;

    ViewHirUnit hir;
    ViewFixture() { hir.templates.push_back({root, {}}); }

    AgentNodeDescriptor& add(std::string kind, std::string label, uint32_t parent = 0, uint32_t tid = root) {
        auto& view = *std::ranges::find(hir.templates, tid, &ViewTemplate::template_id);
        const auto index = uint32_t(view.nodes.size());
        if (parent) view.nodes[parent - 1].children.push_back({ChildKind::Node, index});
        view.nodes.emplace_back().structural_slot_id = index + 1;
        auto& d = hir.agent_descriptors.emplace_back();
        d.template_id = tid;
        d.structural_slot_id = index + 1;
        d.component_kind = std::move(kind);
        d.label = std::move(label);
        d.origin = AgentValueOrigin::Public;
        return d;
    }

    void action(AgentNodeDescriptor& d, std::string name, std::vector<CodecId> args = {}) {
        const auto index = static_cast<uint32_t>(hir.callback_imports.size());
        hir.callback_imports.push_back({index + 1, index + 101, CallbackRole::AgentActionEntry, true, name});
        d.actions.push_back({std::move(name), index, std::move(args)});
    }

    std::unique_ptr<AgentBridge> load(AgentHost host = {}) const {
        const auto trusted = serialize_view_hir_json(hir);
        return std::make_unique<AgentBridge>(trusted, generate_view_hir_agent_sidecar(trusted), std::move(host));
    }

    AgentNodeDescriptor& input(std::string kind, std::string label, CodecId codec, uint32_t parent = 0) {
        auto& d = add(std::move(kind), std::move(label), parent);
        action(d, "set_value", {codec});
        action(d, "clear");
        return d;
    }
};

Literal word(std::string_view text) { return {CodecId::GermanString24, 0, std::string(text)}; }
Literal number(uint32_t value) { return {CodecId::U32, value, {}}; }
Literal flag(bool value) { return {CodecId::Bool, value, {}}; }

struct Controller {
    AgentState state;
    size_t writes = 0;

    AgentDispatch write(const AgentInvocation& call) {
        check(call.change.source == ChangeSource::Agent && call.change.committed && call.callback_import);
        check(call.expected_version == state.version);
        ++writes;
        ++state.version;
        state.value = call.args.empty() ? std::nullopt : std::optional(call.args.front());
        return {.committed = true};
    }

    AgentMount bind(uint32_t slot, std::optional<AgentHandle> parent = {}, std::string key = {},
                    uint32_t tid = ViewFixture::root) {
        return AgentMount{
            .template_id = tid, .structural_slot_id = slot, .parent = parent, .key = std::move(key),
            .read = [this] { return state; },
            .dispatch = [this](const auto& call, auto) { return write(call); },
        };
    }

    void human(AgentBridge& bridge, AgentHandle handle, Literal next, bool committed = true) {
        auto previous = state.value;
        state.value = next;
        if (committed) ++state.version;
        bridge.record_change(handle, previous, next, {ChangeSource::Keyboard, ChangeReason::InputChange, committed});
    }
};

struct Panel {
    bool open = false;
    size_t openings = 0;
    uint64_t version = 0;
    AgentMount bind(uint32_t slot, std::optional<AgentHandle> parent = {}) {
        return AgentMount{.template_id = ViewFixture::root, .structural_slot_id = slot, .parent = parent,
            .read = [this] { return AgentState{.is_open = open, .version = version}; },
            .disclose = [this](const AgentInvocation& call) {
                check(call.reveal && call.action == "reveal" && call.expected_version == version);
                check(!open);
                open = true;
                ++openings;
                const auto opened_at = ++version;
                return [this, opened_at] {
                    if (version != opened_at) return;
                    open = false;
                    ++version;
                };
            }};
    }
};

std::string ref_at(AgentBridge& bridge, std::string label) {
    const Reply found(bridge.query(AgentQuery{.text = std::move(label)}));
    check(found.at("entries").items().size() == 1);
    return found.at("entries").items()[0].at("ref").text();
}

void stale_handles_and_authentication() {
    ViewFixture view;
    view.input("Input", "Account alias", CodecId::GermanString24);
    const auto trusted = serialize_view_hir_json(view.hir);
    auto sidecar = generate_view_hir_agent_sidecar(trusted);
    const auto stale_artifact = trusted + '\n';
    try {
        AgentBridge stale(stale_artifact, sidecar);
        check(false);
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).find("view_digest") != std::string_view::npos);
    }

    AgentBridge bridge(trusted, sidecar);
    Controller alias{.state = {.value = word("original")}};
    const auto old = bridge.mount(alias.bind(1, {}, "row"));
    const auto old_ref = ref_at(bridge, "alias");
    check(bridge.unmount(old));
    const auto next = bridge.mount(alias.bind(1, {}, "row"));
    check(next.idx == old.idx && next.generation != old.generation && ref_at(bridge, "alias") != old_ref);
    check(!bridge.unmount(old));
    const Reply stale_text(bridge.act("{\"steps\":[{\"ref\":\"" + old_ref +
                                     "\",\"action\":\"set_value\",\"args\":[\"stale\"]}]}"));
    const Reply stale_handle(bridge.act("{\"steps\":[{\"ref\":{\"idx\":" + std::to_string(old.idx) +
        ",\"generation\":" + std::to_string(old.generation) + "},\"action\":\"clear\",\"args\":[]}]}"));
    const Reply descriptor(bridge.act(R"({"steps":[{"ref":"d:1:1","action":"clear","args":[]}]})"));
    check(stale_text.code() == "stale_ref" && stale_handle.code() == "stale_ref" && descriptor.code() == "stale_ref");
    check(stale_text.at("steps").items().empty() && alias.writes == 0);
    const Reply current(bridge.act("{\"steps\":[{\"ref\":{\"idx\":" + std::to_string(next.idx) +
        ",\"generation\":" + std::to_string(next.generation) + "},\"action\":\"clear\",\"args\":[]}]}"));
    check(current.at("ok").flag() && alias.writes == 1);
}

void semantic_resolution() {
    ViewFixture view;
    auto& first = view.input("TextInput", "Café", CodecId::GermanString24);
    first.section_chain = {"Profile"};
    auto& second = view.input("OtherInput", "Café alerts", CodecId::GermanString24);
    second.section_chain = {"Notifications"};
    auto& hidden = view.input("Input", "Cafe trap", CodecId::GermanString24);
    hidden.policy_kind = AgentPolicy::Hidden;
    auto& list = view.input("Select", "Delivery", CodecId::EnumTag32);
    list.agent_flags = FLAG_CLOSED_DOMAIN;
    list.value_domain = {.kind = AgentDomainKind::ClosedItems,
                         .items = {{int64_t(1), "Résumé only"}, {int64_t(2), "All"}}};
    view.add("Dialog", "Review");
    auto& button = view.add("Button", "Primary", 5);
    view.action(button, "press");
    auto bridge = view.load();

    Controller a, b, invisible, collection, dialog, commit;
    dialog.state.is_open = true;
    dialog.state.popup = true;
    commit.state.button_text = "Publish now";
    bridge->mount(a.bind(1));
    bridge->mount(b.bind(2));
    bridge->mount(invisible.bind(3));
    bridge->mount(collection.bind(4));
    const auto dialog_ref = bridge->mount(dialog.bind(5));
    bridge->mount(commit.bind(6, dialog_ref));

    const Reply ambiguous(bridge->act(R"({"steps":[{"ref":"cafe","action":"set_value","args":["x"]}]})"));
    const auto& candidates = ambiguous.at("failed_step").at("candidates").items();
    check(ambiguous.code() == "ambiguous_target" && candidates.size() == 2);
    check(candidates[0].at("label").text() == "Café" && candidates[1].at("label").text() == "Café alerts");
    check(!candidates[0].at("ref").text().empty() && !candidates[1].at("ref").text().empty());
    check(a.writes == 0 && b.writes == 0 && invisible.writes == 0);

    const Reply lookup(bridge->query(R"({"text":"CAFE"})"));
    check(lookup.at("entries").items().size() == 2);
    const Reply bad_word(bridge->query(R"({"text":"caf"})"));
    check(bad_word.at("entries").items().empty());
    const Reply scoped(bridge->act(R"({"steps":[
        {"ref":"Notifications > CAFE","action":"set_value","args":["section"]},
        {"ref":"TextInput","action":"set_value","args":["kind"]},
        {"ref":"resume","action":"set_value","args":[1]},
        {"ref":"Publish now","action":"press","args":[]}
    ]})"));
    check(scoped.at("ok").flag());
    check(a.state.value == word("kind") && b.state.value == word("section") && collection.state.value->bits == 1);
    check(commit.writes == 1);
    const Reply snapshot(bridge->snapshot());
    check(snapshot.items()[0].at("component").text() == "Dialog");
    check(snapshot.wire.find("Cafe trap") == std::string::npos);
}

void same_row_and_virtual_query() {
    ViewFixture view;
    auto& list = view.add("VirtualList", "Directory");
    list.agent_flags = FLAG_VIRTUAL_SOURCE;
    view.hir.templates[0].nodes[0].children.push_back({.kind = ChildKind::Each, .index = 2, .structural_slot_id = 100, .expression = {{.value = number(1)}}});
    view.hir.templates.push_back({2, {}});
    view.add("Text", "Display name", 0, 2);
    view.hir.templates[1].nodes[0].primitive = PrimitiveKind::Text;
    auto& action = view.add("Button", "Staff actions", 0, 2);
    action.row_text_slot = 1;
    view.action(action, "press");
    auto bridge = view.load();

    auto list_mount = AgentMount{.template_id = ViewFixture::root, .structural_slot_id = 1};
    list_mount.virtual_page = [](size_t from, size_t limit) {
        check(limit == 50 && from <= 56);
        AgentVirtualPage page;
        for (size_t i = from; i < std::min(size_t(56), from + limit); ++i)
            page.rows.push_back({2, 1, "Person " + std::to_string(i), {}});
        if (from + limit < 56) page.from = from + limit;
        return page;
    };
    const auto root = bridge->mount(std::move(list_mount));
    Controller name{.state = {.value = word("Priyá Shah")}}, command;
    bridge->mount(name.bind(1, root, "priya", 2));
    bridge->mount(command.bind(2, root, "priya", 2));
    const Reply row(bridge->act(R"({"steps":[{"ref":"PRIYA SHAH","action":"press","args":[]}]})"));
    check(row.at("ok").flag() && command.writes == 1);
    const Reply first(bridge->query(R"({"within":"Directory"})"));
    check(first.at("entries").items().size() == 50 && first.at("from").number<size_t>() == 50);
    const Reply second(bridge->query(R"({"within":"Directory","from":50})"));
    check(second.at("entries").items().size() == 6 && !second.at("from").present());
    check(second.at("entries").items()[0].at("off_page").flag());
}

void private_confirmation() {
    ViewFixture view;
    auto& parent = view.add("Section", "Security");
    parent.policy_kind = AgentPolicy::Confirm;
    parent.confirmation_prompt = "Approve credential change?";
    auto& token = view.input("PasswordInput", "Access token", CodecId::GermanString24, 1);
    token.section_chain = {"Security"};
    token.origin = AgentValueOrigin::Sensitive;
    auto& hidden = view.input("Input", "Recovery secret", CodecId::GermanString24, 1);
    hidden.policy_kind = AgentPolicy::Hidden;
    Controller pin{.state = {.value = word("old-secret"), .is_set = true, .error = "error-with-old-secret"}};
    Controller trash{.state = {.value = word("hidden-secret")}};
    size_t approvals = 0, validations = 0;
    auto bridge = view.load({.allow = [&](const auto& call, auto prompt, auto, auto) {
        check(!call.reveal && prompt == "Approve credential change?" && call.action == "set_value");
        ++approvals;
        return AgentDecision::Allow;
    }});
    const auto root = bridge->mount({.template_id = ViewFixture::root, .structural_slot_id = 1});
    auto pin_mount = pin.bind(2, root, "old-secret-key");
    pin_mount.validate = [&](const auto& call) -> std::optional<std::string> {
        ++validations;
        if (pin.state.value == call.args.front()) return "equal-error-old-secret";
        return {};
    };
    const auto handle = bridge->mount(std::move(pin_mount));
    bridge->mount(trash.bind(3, root));
    const auto ref = ref_at(*bridge, "access token");

    const Reply attempted_read(bridge->act(R"({"steps":[{"ref":"Access token","action":"expect","args":["old-secret"]}]})"));
    check(attempted_read.code() == "policy_denied" && approvals == 0 && validations == 0);
    const Reply identical(bridge->act(R"({"steps":[{"ref":"Access token","action":"set_value","args":["old-secret"]}]})"));
    const auto identical_snapshot = bridge->snapshot();
    const Reply different(bridge->act(R"({"steps":[{"ref":"Access token","action":"set_value","args":["new-secret"]}]})"));
    const auto different_snapshot = bridge->snapshot();
    check(identical.at("ok").flag() && different.at("ok").flag() && approvals == 2 && validations == 2 && pin.writes == 1);
    for (const auto key : {"ok", "steps", "reveals", "values"})
        check(identical.at(key) == different.at(key));
    check(identical.at("values").at(ref).text() == "[redacted]" && identical_snapshot == different_snapshot);
    pin.human(*bridge, handle, word("new-human-secret"));
    const Reply observe(bridge->observe());
    const Reply history(bridge->history());
    const Reply undo(bridge->undo_source(UndoSource::Agent));
    check(observe.items().size() == 1 && observe.items()[0].at("previous").text() == "[redacted]");
    check(history.items().size() == 3 && undo.at("skipped").items().size() == 2 &&
          undo.at("reverted_entry_ids").items().empty());
    for (const auto& record : history.items()) {
        check(record.at("redacted").flag() && record.at("key").text() == "value");
        check(record.at("previous").text() == "[redacted]" && record.at("value").text() == "[redacted]");
    }
    for (const auto& transcript : {attempted_read.wire, identical.wire, different.wire, observe.wire, history.wire,
                                   undo.wire, identical_snapshot, different_snapshot, bridge->query(R"({})")}) {
        if (transcript != undo.wire && transcript != attempted_read.wire)
            check(transcript.find("[redacted]") != std::string::npos);
        check(transcript.find("old-secret") == std::string::npos && transcript.find("new-secret") == std::string::npos);
        check(transcript.find("new-human-secret") == std::string::npos && transcript.find("hidden-secret") == std::string::npos);
    }
    check(pin.state.value == word("new-human-secret"));
}

void cancelled_secret_step_is_not_committed() {
    ViewFixture view;
    auto& token = view.input("PasswordInput", "Access token", CodecId::GermanString24);
    token.origin = AgentValueOrigin::Sensitive;
    Controller secret{.state = {.value = word("old-secret"), .is_set = true}};
    size_t validations = 0;
    std::stop_source stop;
    auto binding = secret.bind(1);
    binding.validate = [&](const auto&) -> std::optional<std::string> {
        ++validations;
        stop.request_stop();
        return "private-validation-detail";
    };
    auto bridge = view.load();
    bridge->mount(std::move(binding));

    const Reply result(bridge->act(
        R"({"steps":[{"ref":"Access token","action":"set_value","args":["new-secret"]}]})",
        stop.get_token()));
    check(result.code() == "cancelled" && result.at("steps").items().empty());
    check(result.wire.find("private-validation-detail") == std::string::npos &&
          result.wire.find("old-secret") == std::string::npos &&
          result.wire.find("new-secret") == std::string::npos);
    check(validations == 1 && secret.writes == 0 && secret.state.value == word("old-secret"));
    check(bridge->history() == "[]");
}

void preflight_and_reveal() {
    ViewFixture view;
    auto& outer = view.add("Tabs", "Settings");
    outer.agent_flags = FLAG_REVEALS_CHILDREN;
    auto& inner = view.add("Accordion", "Advanced", 1);
    inner.agent_flags = FLAG_REVEALS_CHILDREN;
    inner.section_chain = {"Settings"};
    auto& volume = view.input("Slider", "Volume", CodecId::U32, 2);
    volume.section_chain = {"Settings", "Advanced"};
    volume.value_domain = {.kind = AgentDomainKind::Number, .min = 0, .max = 10, .step = 2};
    auto& choice = view.input("Select", "Frequency", CodecId::EnumTag32);
    choice.agent_flags = FLAG_CLOSED_DOMAIN;
    choice.value_domain = {.kind = AgentDomainKind::ClosedItems, .items = {{int64_t{7}, "Weekly"}}};
    view.input("Counter", "Big integer", CodecId::U64);
    size_t approvals = 0;
    auto bridge = view.load({.allow = [&](const auto& call, auto, auto, auto) {
        check(call.reveal);
        ++approvals;
        return AgentDecision::Allow;
    }});
    Panel a, b;
    Controller value{.state = {.value = number(0)}}, option, big;
    const auto first = bridge->mount(a.bind(1));
    const auto second = bridge->mount(b.bind(2, first));
    bridge->mount(value.bind(3, second));
    bridge->mount(option.bind(4));
    bridge->mount(big.bind(5));
    const Reply before(bridge->snapshot());
    check(before.items().back().at("closed").items().size() == 1 &&
          before.items().back().at("closed").items()[0].items()[0].text() == "Settings");

    const Reply invalid(bridge->act(R"({"steps":[
        {"ref":"Settings > Advanced > Volume","action":"set_value","args":[2]},
        {"ref":"Volume","action":"set_value","args":[3]}
    ]})"));
    check(invalid.code() == "invalid_structure" && invalid.at("failed_step").at("index").number<int>() == 1);
    check(invalid.at("steps").items().empty() && invalid.at("reveals").items().empty());
    check(approvals == 0 && a.openings == 0 && b.openings == 0 && value.writes == 0 && bridge->history() == "[]");

    const Reply disallowed_item(bridge->act(R"({"steps":[{"ref":"Frequency","action":"set_value","args":[8]}]})"));
    check(disallowed_item.code() == "invalid_structure" &&
          disallowed_item.at("failed_step").at("allowed_values").items()[0].number<int>() == 7);
    const Reply wrong_codec(bridge->act(R"({"steps":[{"ref":"Big integer","action":"set_value","args":[1]}]})"));
    check(wrong_codec.code() == "invalid_structure");
    const Reply unsigned_codec(bridge->act(R"({"steps":[
        {"ref":"Big integer","action":"set_value","args":["18446744073709551615"]},
        {"ref":"Big integer","action":"expect","args":["18446744073709551614"]}]})"));
    check(unsigned_codec.code() == "expect_failed" && unsigned_codec.at("steps").items().size() == 1);
    const Reply expect_closed(bridge->act(R"({"steps":[{"ref":"Volume","action":"expect","args":[0]}]})"));
    check(expect_closed.at("ok").flag() && !expect_closed.at("steps").items()[0].at("committed").flag() && approvals == 0);

    const Reply query(bridge->query(R"({"text":"Volume","closed":true})"));
    check(query.at("entries").items().size() == 1 && approvals == 2 && !a.open && !b.open);
    const Reply success(bridge->act(R"({"steps":[{"ref":"Volume","action":"set_value","args":[6]}]})"));
    const auto& reveals = success.at("reveals").items();
    check(success.at("ok").flag() && reveals.size() == 2 && a.open && b.open && value.state.value == number(6));
    check(reveals[0].at("section_chain").items().size() == 1 && reveals[1].at("section_chain").items().size() == 2);
}

void approval_drift_and_partial_turns() {
    ViewFixture view;
    view.input("Slider", "Volume", CodecId::U32);
    view.add("Accordion", "Advanced").agent_flags = FLAG_REVEALS_CHILDREN;
    auto& guard = view.input("Input", "Guarded", CodecId::GermanString24, 2);
    guard.policy_kind = AgentPolicy::Confirm;
    guard.confirmation_prompt = "Apply?";
    Controller volume{.state = {.value = number(0)}}, guarded{.state = {.value = word("initial")}};
    Panel panel;
    enum { Drift, Cancel, Expire, Remount } mode = Drift;
    AgentHost::Time now{};
    std::stop_source stop;
    AgentHandle target{}, panel_handle{};
    AgentBridge* host_bridge = nullptr;
    auto bridge = view.load({
        .allow = [&](const auto& call, std::string_view prompt, auto deadline, auto token) {
            if (call.reveal) return AgentDecision::Allow;
            check(prompt == "Apply?" && deadline > now);
            if (mode == Drift) guarded.human(*host_bridge, target, word("human edit"));
            if (mode == Cancel) {
                stop.request_stop();
                check(token.stop_requested());
            }
            if (mode == Expire) now = deadline;
            if (mode == Remount) {
                check(host_bridge->unmount(target));
                target = host_bridge->mount(guarded.bind(3, panel_handle));
            }
            return AgentDecision::Allow;
        },
        .monotonic_now = [&] { return now; },
    });
    host_bridge = bridge.get();
    bridge->mount(volume.bind(1));
    panel_handle = bridge->mount(panel.bind(2));
    target = bridge->mount(guarded.bind(3, panel_handle));
    for (const auto code : {"validation_failed", "cancelled", "approval_expired", "stale_ref"}) {
        stop = std::stop_source{};
        const auto next = std::to_string(volume.state.value->bits + 1);
        const Reply result(bridge->act("{\"steps\":[{\"ref\":\"Volume\",\"action\":\"set_value\",\"args\":[" + next +
            R"(]},{"ref":"Guarded","action":"set_value","args":["agent"]}]})", stop.get_token()));
        check(result.code() == code && result.at("failed_step").at("index").number<size_t>() == 1);
        const auto& steps = result.at("steps").items();
        check(steps.size() == 1 && steps[0].at("index").number<size_t>() == 0 && steps[0].at("committed").flag());
        check(result.at("reveals").items().empty() && !panel.open);
        check(volume.state.value->bits == volume.writes && guarded.writes == 0);
        if (mode == Drift) mode = Cancel;
        else if (mode == Cancel) mode = Expire;
        else mode = Remount;
    }
    check(guarded.state.value == word("human edit") && panel.openings == 4);
}

void a_pending_approval_is_single_flight() {
    ViewFixture view;
    auto& guarded = view.input("Input", "Guarded", CodecId::GermanString24);
    guarded.policy_kind = AgentPolicy::Confirm;
    guarded.confirmation_prompt = "Approve?";
    auto& ghost = view.add("Button", "Approve");
    ghost.policy_kind = AgentPolicy::Hidden;
    view.action(ghost, "press");
    std::promise<void> pending, release, attacker_started;
    auto release_signal = release.get_future();
    size_t approvals = 0;
    auto bridge = view.load({.allow = [&](const auto&, auto, auto, auto) {
        ++approvals;
        pending.set_value();
        release_signal.wait();
        return AgentDecision::Allow;
    }});
    Controller field, approval_control;
    bridge->mount(field.bind(1));
    bridge->mount(approval_control.bind(2));
    auto first = std::async(std::launch::async, [&] {
        return bridge->act(R"({"steps":[{"ref":"Guarded","action":"set_value","args":["safe"]}]})");
    });
    pending.get_future().wait();
    auto attacker = std::async(std::launch::async, [&] {
        attacker_started.set_value();
        return bridge->act(R"({"steps":[{"ref":"Approve","action":"press","args":[]}]})");
    });
    attacker_started.get_future().wait();
    const bool queued = attacker.wait_for(std::chrono::seconds(0)) == std::future_status::timeout;
    release.set_value();
    const Reply allowed(first.get()), blocked(attacker.get());
    check(queued && allowed.at("ok").flag() && blocked.code() == "target_not_found");
    check(allowed.at("turn_id").number<uint64_t>() < blocked.at("turn_id").number<uint64_t>());
    check(approvals == 1 && approval_control.writes == 0 && field.writes == 1);
}

void closed_query_drops_retired_refs() {
    ViewFixture view;
    view.input("Input", "Visible entry", CodecId::GermanString24);
    view.add("Accordion", "Advanced").agent_flags = FLAG_REVEALS_CHILDREN;
    Controller field{.state = {.value = word("value")}};
    AgentHandle target{};
    AgentBridge* host_bridge = nullptr;
    bool retired = false;
    auto bridge = view.load({.allow = [&](const auto& call, auto, auto, auto) {
        check(call.reveal && !retired);
        check(host_bridge->unmount(target));
        retired = true;
        return AgentDecision::Allow;
    }});
    host_bridge = bridge.get();
    target = bridge->mount(field.bind(1));
    Panel panel;
    bridge->mount(panel.bind(2));
    const auto stale_ref = ref_at(*bridge, "Visible entry");

    const Reply query(bridge->query(AgentQuery{.closed = true}));
    check(retired && !panel.open);
    check(query.wire.find(stale_ref) == std::string::npos);
    check(std::ranges::none_of(query.at("entries").items(), [](const auto& entry) {
        return entry.at("label").text() == "Visible entry";
    }));
}

void closed_virtual_probe_keeps_live_refs() {
    ViewFixture view;
    auto& list = view.add("VirtualList", "Virtual directory");
    list.agent_flags = FLAG_VIRTUAL_SOURCE | FLAG_REVEALS_CHILDREN;
    auto& row = view.add("Button", "Row action");
    view.action(row, "press");
    bool open = false;
    uint64_t version = 0;
    AgentHandle row_handle{};
    size_t approvals = 0;
    auto bridge = view.load({.allow = [&](const AgentInvocation& call, auto, auto, auto) {
        check(call.reveal);
        ++approvals;
        return AgentDecision::Allow;
    }});
    AgentMount list_mount{
        .template_id = ViewFixture::root, .structural_slot_id = 1,
        .read = [&] { return AgentState{.is_open = open, .version = version}; },
        .virtual_page = [&](size_t from, size_t limit) {
            check(from == 0 && limit == 3);
            AgentVirtualPage page;
            page.rows.push_back({ViewFixture::root, 2, "Row action", row_handle});
            return page;
        },
        .disclose = [&](const AgentInvocation&) {
            open = true;
            const auto opened_at = ++version;
            return [&, opened_at] {
                if (version != opened_at) return;
                open = false;
                ++version;
            };
        },
    };
    const auto root = bridge->mount(std::move(list_mount));
    Controller action;
    row_handle = bridge->mount(action.bind(2, root, "row"));
    const Reply query(bridge->query(
        R"({"within":"Virtual directory","probe_closed":true,"text":"Row action"})"));
    const auto& entries = query.at("entries").items();
    check(approvals == 1 && !open);
    check(entries.size() == 1 && entries.front().at("label").text() == "Row action");
    check(!entries.front().at("off_page").present());
    check(entries.front().at("ref").text() == "c" + std::to_string(row_handle.generation));
    check(entries.front().at("actions").items().size() == 1 &&
          entries.front().at("actions").items().front().text() == "press");
}

void open_virtual_list_probes_closed_descendants() {
    ViewFixture view;
    view.add("VirtualList", "Directory").agent_flags = FLAG_VIRTUAL_SOURCE;
    view.add("Text", "Contact", 1);
    view.add("Accordion", "Row details", 1).agent_flags = FLAG_REVEALS_CHILDREN;
    view.add("Accordion", "More details", 3).agent_flags = FLAG_REVEALS_CHILDREN;
    view.add("Text", "Detail entry", 4);

    Panel outer, inner;
    Controller row, detail;
    AgentHandle row_handle{}, inner_handle{};
    bool allow = false;
    size_t approvals = 0, page_reads = 0;
    auto bridge = view.load({.allow = [&](const AgentInvocation& call, auto, auto, auto) {
        check(call.reveal);
        ++approvals;
        return allow ? AgentDecision::Allow : AgentDecision::Deny;
    }});
    const auto root = bridge->mount({.template_id = ViewFixture::root, .structural_slot_id = 1,
        .read = [] { return AgentState{.is_open = true}; },
        .virtual_page = [&](size_t from, size_t limit) {
            check(from == 7 && limit == VirtualDataSource::page_size);
            ++page_reads;
            return AgentVirtualPage{{{ViewFixture::root, 2, "Mounted row", row_handle},
                                     {ViewFixture::root, 2, "Off-page row", {}}}, from + 2};
        }});
    row_handle = bridge->mount(row.bind(2, root));
    const auto outer_handle = bridge->mount(outer.bind(3, root));
    auto inner_mount = inner.bind(4, outer_handle);
    inner_mount.disclose = [&, open = std::move(inner_mount.disclose)](const AgentInvocation& call) {
        auto restore = open(call);
        const auto transient = bridge->mount(detail.bind(5, inner_handle));
        return [&, transient, restore = std::move(restore)] {
            bridge->unmount(transient);
            restore();
        };
    };
    inner_handle = bridge->mount(std::move(inner_mount));

    const Reply ordinary(bridge->query(R"({"within":"Directory","from":7})"));
    check(ordinary.at("entries").items().size() == 2 && approvals == 0);
    const Reply denied(bridge->query(R"({"within":"Directory","from":7,"closed":true})"));
    check(denied.at("code").text() == "approval_denied" && approvals == 1 && !outer.open);

    allow = true;
    const Reply probed(bridge->query(R"({"within":"Directory","from":7,"probe_closed":true})"));
    check(approvals == 3 && page_reads == 3 && !outer.open && !inner.open);
    check(probed.at("from").number<size_t>() == 9);
    const auto& entries = probed.at("entries").items();
    check(entries.size() == 4);
    check(entries[0].at("ref").text() == "c" + std::to_string(row_handle.generation));
    check(entries[1].at("label").text() == "Off-page row" && entries[1].at("off_page").flag());
    check(entries[2].at("label").text() == "More details");
    check(entries[3].at("label").text() == "Detail entry" && entries[3].at("off_page").flag() &&
          !entries[3].at("ref").present());
}

void cross_thread_commit_callback() {
    ViewFixture view;
    view.input("Input", "Remote field", CodecId::GermanString24);
    auto bridge = view.load();
    Controller field{.state = {.value = word("before")}};
    std::promise<void> callback_done;
    auto callback_finished = callback_done.get_future();
    std::thread callback;
    auto binding = field.bind(1);
    binding.dispatch = [&](const AgentInvocation& call, auto) {
        auto result = field.write(call);
        callback = std::thread([&] {
            bridge->record_change(call.target, word("before"), word("after"),
                                  {ChangeSource::Agent, call.change.reason, true, call.change.turn_id});
            callback_done.set_value();
        });
        if (callback_finished.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
            return AgentDispatch{.committed = true, .error = "commit callback blocked"};
        return result;
    };
    bridge->mount(std::move(binding));

    const Reply reply(bridge->act(R"({"steps":[{"ref":"Remote field","action":"set_value","args":["after"]}]})"));
    if (callback.joinable()) callback.join();
    const Reply history(bridge->history());
    check(reply.at("ok").flag() && reply.at("steps").items().size() == 1 &&
          reply.at("steps").items()[0].at("committed").flag());
    check(history.items().size() == 1 && history.items()[0].at("value").text() == "after");
    check(field.writes == 1 && field.state.value == word("after"));
}

void editing_guard_is_rechecked_at_controller_entry() {
    ViewFixture view;
    view.input("Input", "Guarded write", CodecId::GermanString24);
    Controller controller{.state = {.value = word("before")}};
    bool editing = false;
    bool on_ui = false;
    size_t validations = 0;
    auto bridge = view.load({
        .allow_dispatch = [&](const AgentInvocation&) { return !editing; },
        .dispatch_to_ui = [&](const std::function<void()>& dispatch) {
            on_ui = true;
            try {
                dispatch();
            } catch (...) {
                on_ui = false;
                throw;
            }
            on_ui = false;
        },
    });
    auto binding = controller.bind(1);
    binding.validate = [&](const AgentInvocation&) -> std::optional<std::string> {
        ++validations;
        editing = true;
        return {};
    };
    binding.dispatch = [&](const AgentInvocation& call, std::stop_token) {
        check(on_ui);
        return controller.write(call);
    };
    bridge->mount(std::move(binding));

    const Reply blocked(bridge->act(
        R"({"steps":[{"ref":"Guarded write","action":"set_value","args":["after"]}]})"));
    check(blocked.code() == "human_editing" && blocked.at("steps").items().empty());
    check(validations == 1 && controller.writes == 0 && controller.state.value == word("before"));
}

void committed_postcondition_and_simulator() {
    ViewFixture view;
    view.input("Input", "Display name", CodecId::GermanString24);
    auto bridge = view.load();
    SimWindow sim({320, 240});
    const auto root = sim.create_node(kNoNode, {});
    const auto text = sim.create_node(root, {.primitive = PrimitiveKind::Text, .text = "Original"});
    (void)sim.commit();
    Controller field{.state = {.value = word("Original")}};
    auto binding = field.bind(1);
    binding.dispatch = [&](const auto& call, auto) {
        auto result = field.write(call);
        field.state.value = word("Normalized");
        sim.set_text(text, field.state.value->text);
        (void)sim.commit();
        return result;
    };
    bridge->mount(std::move(binding));
    const Reply result(bridge->act(R"({"steps":[{"ref":"Display name","action":"set_value","args":["Requested"]}]})"));
    check(result.code() == "validation_failed" && result.at("failed_step").at("index").number<size_t>() == 0);
    check(result.at("steps").items().size() == 1 && result.at("steps").items()[0].at("committed").flag());
    const Reply history(bridge->history());
    check(history.items().size() == 1 && history.items()[0].at("value").text() == "Normalized");
    check(sim.last_commit_mount_ops() > 0);
}

void host_read_failures_are_contained() {
    ViewFixture view;
    view.input("Input", "Public fragile", CodecId::GermanString24);
    auto& masked = view.input("Input", "Masked fragile", CodecId::GermanString24);
    masked.policy_kind = AgentPolicy::Redact;
    Controller visible{.state = {.value = word("visible-before")}};
    Controller hidden{.state = {.value = word("hidden-before")}};
    bool fail_visible = true, fail_hidden = true;
    auto visible_mount = visible.bind(1);
    visible_mount.read = [&] {
        if (fail_visible) throw std::runtime_error("host-visible-detail");
        return visible.state;
    };
    auto hidden_mount = hidden.bind(2);
    hidden_mount.read = [&] {
        if (fail_hidden) throw std::runtime_error("host-hidden-detail");
        return hidden.state;
    };
    hidden_mount.dispatch = [&](const AgentInvocation& call, auto) {
        auto result = hidden.write(call);
        fail_hidden = true;
        return result;
    };
    auto bridge = view.load();
    bridge->mount(std::move(visible_mount));
    bridge->mount(std::move(hidden_mount));

    const Reply snapshot(bridge->snapshot());
    std::optional<Json> public_entry;
    std::optional<Json> masked_entry;
    for (const auto& entry : snapshot.items()) {
        if (entry.at("label").text() == "Public fragile") public_entry = entry;
        if (entry.at("label").text() == "Masked fragile") masked_entry = entry;
    }
    check(public_entry && masked_entry);
    check(public_entry->at("error").text() == "state read failed");
    check(masked_entry->at("error").text() == "[redacted]");
    check(snapshot.wire.find("host-visible-detail") == std::string::npos &&
          snapshot.wire.find("host-hidden-detail") == std::string::npos);

    fail_visible = false;
    fail_hidden = false;
    const Reply act(bridge->act(R"({"steps":[
        {"ref":"Public fragile","action":"set_value","args":["visible-after"]},
        {"ref":"Masked fragile","action":"set_value","args":["hidden-after"]}]})"));
    check(act.code() == "validation_failed" && act.at("failed_step").at("index").number<size_t>() == 1);
    check(act.at("failed_step").at("diagnostic").text() == "[redacted]");
    const auto& steps = act.at("steps").items();
    check(steps.size() == 2 && steps[0].at("committed").flag() && steps[1].at("committed").flag());
    check(act.wire.find("host-visible-detail") == std::string::npos &&
          act.wire.find("host-hidden-detail") == std::string::npos);
    const Reply history(bridge->history());
    check(history.items().size() == 1 && history.items()[0].at("value").text() == "visible-after");
}

void undo_preserves_human_edits() {
    ViewFixture view;
    view.input("Slider", "Volume", CodecId::U32);
    view.input("Slider", "Speed", CodecId::U32);
    view.input("Slider", "Brightness", CodecId::U32);
    auto bridge = view.load();
    Controller volume{.state = {.value = number(1)}};
    Controller speed{.state = {.value = number(10)}};
    Controller brightness{.state = {.value = number(40)}};
    const auto a = bridge->mount(volume.bind(1));
    bridge->mount(speed.bind(2));
    const auto b = bridge->mount(brightness.bind(3));
    const Reply first(bridge->act(R"({"steps":[
        {"ref":"Volume","action":"set_value","args":[2]},
        {"ref":"Speed","action":"set_value","args":[20]},
        {"ref":"Brightness","action":"set_value","args":[50]}]})"));
    check(first.at("ok").flag());
    volume.human(*bridge, a, number(3), false);
    volume.human(*bridge, a, number(4));
    brightness.human(*bridge, b, number(60));
    const Reply next(bridge->act(R"({"steps":[{"ref":"Volume","action":"set_value","args":[5]}]})"));
    check(next.at("ok").flag());
    const Reply undo(bridge->undo_source(UndoSource::Agent));
    check(undo.at("skipped").items().empty() && undo.at("reverted_entry_ids").items().size() == 4);
    check(volume.state.value == number(4) && speed.state.value == number(10) && brightness.state.value == number(60));
    check(brightness.writes == 1);
    const Reply history(bridge->history());
    check(history.items().size() == 8 && history.items()[0].at("reverted").flag() &&
          history.items()[5].at("reverted").flag());
    check(history.items()[3].at("previous").number<int>() == 2);
    check(history.items()[6].at("source").text() == "Programmatic" &&
          history.items()[6].at("reason").text() == "Restore");
    check(history.items()[0].at("source").at("turn_id").number<uint64_t>() == first.at("turn_id").number<uint64_t>());
    check(history.items()[0].at("reason").text() == "InputChange");
    const Reply observation(bridge->observe(4));
    check(observation.items().size() == 3 && observation.items()[0].at("source").text() == "Keyboard" &&
          observation.items()[0].at("value").number<int>() == 60);
    const Reply repeat(bridge->undo_source(UndoSource::Agent));
    check(repeat.at("reverted_entry_ids").items().empty());
}

void undo_drift_and_keyed_removal() {
    ViewFixture view;
    auto& field = view.input("Slider", "Volume", CodecId::U32);
    field.policy_kind = AgentPolicy::Confirm;
    field.confirmation_prompt = "Update volume?";
    auto& collection = view.add("List", "People");
    view.action(collection, "remove", {CodecId::GermanString24});
    view.action(collection, "restore", {CodecId::GermanString24});
    view.add("Label", "A person", 2);
    Controller volume{.state = {.value = number(1)}}, row{.state = {.value = word("Kept name")}};
    AgentHandle field_handle{}, item_handle{};
    AgentBridge* host_bridge = nullptr;
    auto bridge = view.load({.allow = [&](const auto& call, auto, auto, auto) {
        if (call.change.reason == ChangeReason::Restore) volume.human(*host_bridge, field_handle, number(9));
        return AgentDecision::Allow;
    }});
    host_bridge = bridge.get();
    field_handle = bridge->mount(volume.bind(1));
    AgentHandle owner{};
    auto list = AgentMount{.template_id = ViewFixture::root, .structural_slot_id = 2};
    list.dispatch = [&](const AgentInvocation& call, auto) -> AgentDispatch {
        check(call.args.front() == word("key") && call.target == owner);
        if (call.action == "remove") {
            bridge->record_removal(item_handle, owner, call.change);
            check(bridge->unmount(item_handle));
            return {.committed = true};
        }
        check(call.action == "restore" && call.change.reason == ChangeReason::Restore);
        item_handle = bridge->mount(row.bind(3, owner, "key"));
        return {.committed = true, .restored = item_handle};
    };
    owner = bridge->mount(std::move(list));
    item_handle = bridge->mount(row.bind(3, owner, "key"));
    const auto old = item_handle;
    const Reply first(bridge->act(R"({"steps":[
        {"ref":"Volume","action":"set_value","args":[3]},
        {"ref":"People","action":"remove","args":["key"]}]})"));
    check(first.at("ok").flag() && first.at("turn_id").number<uint64_t>() == 1 && !bridge->unmount(old));
    const Reply undo(bridge->undo_source(UndoSource::Agent));
    check(undo.at("restored_keyed_items").items().size() == 1 && item_handle.generation != old.generation);
    const auto& restored = undo.at("restored_keyed_items").items()[0];
    check(restored.at("action").text() == "restore" && restored.at("key").text() == "key" &&
          restored.at("generation").number<uint64_t>() == item_handle.generation);
    check(undo.at("skipped").items().size() == 1 &&
          undo.at("skipped").items()[0].at("code").text() == "validation_failed");
    check(volume.state.value == number(9) && volume.writes == 1);
    const Reply journal(bridge->history());
    check(journal.items()[1].at("label").text() == "People" && journal.items()[1].at("ref_id").text() == restored.at("ref_id").text());
    check(journal.items()[1].at("key").text() == "key.present" && journal.items()[1].at("previous").flag() &&
          !journal.items()[1].at("value").flag());
    const auto restoration = std::ranges::find_if(journal.items(), [](const auto& entry) {
        return entry.at("reason").text() == "Restore" && entry.at("key").text() == "key.present";
    });
    check(restoration != journal.items().end() && restoration->at("value").flag());
    const Reply next(bridge->act(R"({"steps":[]})"));
    check(undo.at("turn_id").number<uint64_t>() == 2 && next.at("turn_id").number<uint64_t>() == 3);
}

void failed_undo_retries_original_baseline() {
    ViewFixture view;
    view.input("Slider", "Volume", CodecId::U32);
    auto bridge = view.load();
    Controller volume{.state = {.value = number(1)}};
    bool fail_restore = true;
    auto binding = volume.bind(1);
    binding.dispatch = [&](const AgentInvocation& call, auto) {
        if (call.change.reason == ChangeReason::Restore && fail_restore) {
            fail_restore = false;
            ++volume.writes;
            ++volume.state.version;
            volume.state.value = number(9);
            return AgentDispatch{.committed = true};
        }
        return volume.write(call);
    };
    bridge->mount(std::move(binding));

    const Reply set(bridge->act(R"({"steps":[{"ref":"Volume","action":"set_value","args":[2]}]})"));
    check(set.at("ok").flag() && volume.state.value == number(2));
    const Reply failed(bridge->undo_source(UndoSource::Agent));
    check(failed.at("reverted_entry_ids").items().empty() && failed.at("skipped").items().size() == 1);
    check(failed.at("skipped").items()[0].at("code").text() == "validation_failed");
    check(volume.state.value == number(9) && volume.writes == 2);

    const Reply retry(bridge->undo_source(UndoSource::Agent));
    check(retry.at("skipped").items().empty() && retry.at("reverted_entry_ids").items().size() == 1);
    check(volume.state.value == number(1) && volume.writes == 3);
    const Reply history(bridge->history());
    check(history.items().size() == 3);
    check(history.items()[1].at("reason").text() == "Restore" &&
          history.items()[1].at("value").number<int>() == 9);
    check(history.items()[2].at("reason").text() == "Restore" &&
          history.items()[2].at("value").number<int>() == 1);
}

void ascii_fastpath_and_unicode_word_boundary_parity() {
    ViewFixture view;
    const std::vector<std::string> labels = {
        "don't_touch",
        "don't retry",
        "version 1.2.3,400;50",
        "namespace:member.field",
        "hyphen-ated/slash@host",
        "double  space\r\nnext_line",
        "Cafe\xcc\x81 decompose",
        "Straße street",
        "订单 详情 Alpha",
    };
    for (const auto& lbl : labels) {
        auto& btn = view.add("Button", lbl);
        view.action(btn, "press");
    }
    auto bridge = view.load();
    std::vector<Controller> ctrls(labels.size());
    for (size_t i = 0; i < labels.size(); ++i) {
        bridge->mount(ctrls[i].bind(static_cast<uint32_t>(i + 1)));
    }

    auto count_matches = [&](std::string_view q) {
        const Reply r(bridge->query(AgentQuery{.text = std::string(q)}));
        return r.at("entries").items().size();
    };

    // UAX #29 WB6/WB7/WB13a/WB13b: apostrophe between letters & underscore join words.
    check(count_matches("don't") == 1);
    check(count_matches("don") == 0);
    check(count_matches("don't_touch") == 1);
    check(count_matches("touch") == 0);
    // UAX #29 WB11/WB12: '.' ',' ';' between digits do not split numbers.
    check(count_matches("1.2.3,400;50") == 1);
    check(count_matches("400") == 0);
    // UAX #29 WB6/WB7: ':' and '.' between letters join words.
    check(count_matches("namespace:member.field") == 1);
    check(count_matches("member") == 0);
    // Hyphen, slash, '@' and CRLF ARE word boundaries in UAX #29.
    check(count_matches("hyphen") == 1 && count_matches("ated") == 1 &&
          count_matches("slash") == 1 && count_matches("host") == 1);
    check(count_matches("next_line") == 1);
    // Diacritic needle ("Café") matches ASCII-folded or NFD-decomposed haystack; non-ASCII needle skips ASCII cleanly.
    check(count_matches("Café") == 1 && count_matches("CAFE") == 1);
    check(count_matches("STRASSE") == 1);
    check(count_matches("ALPHA") == 1);
    check(count_matches("详情") == 1);
}

void reveal_and_snapshot_limits() {
    ViewFixture view;
    for (uint32_t i = 0; i < 25; ++i)
        view.add("Accordion", "Panel " + std::to_string(i), i).agent_flags = FLAG_REVEALS_CHILDREN;
    view.input("Input", "Deep field", CodecId::GermanString24, 25);
    view.add("Switch", "Default toggle");
    size_t approvals = 0;
    auto bridge = view.load({.allow = [&](const auto& call, auto, auto, auto) {
        check(call.reveal);
        ++approvals;
        return AgentDecision::Allow;
    }});
    std::vector<Panel> panels(25);
    std::optional<AgentHandle> parent;
    for (uint32_t i = 0; i < panels.size(); ++i) parent = bridge->mount(panels[i].bind(i + 1, parent));
    Controller deep, toggle{.state = {.value = flag(false)}};
    bridge->mount(deep.bind(26, parent));
    for (size_t i = 0; i < 101; ++i) {
        auto binding = toggle.bind(27, {}, std::to_string(i));
        binding.default_boolean = false;
        bridge->mount(std::move(binding));
    }
    const Reply snapshot(bridge->snapshot());
    check(snapshot.items().size() == 102 && snapshot.items()[100].at("more").number<size_t>() == 2);
    check(!snapshot.items()[1].at("value").present() && snapshot.items()[101].at("closed").items().size() == 1);
    const Reply limit(bridge->act(R"({"steps":[{"ref":"Deep field","action":"set_value","args":["test"]}]})"));
    check(limit.code() == "reveal_limit" && limit.at("reveals").items().empty() && approvals == 24 && deep.writes == 0);
    check(std::ranges::none_of(panels, &Panel::open));
}

constexpr std::string_view kova_program = R"KOVA(
import std.collections.{Vec}
import x.ui.agent
import x.ui.command_reg
import x.ui.controller
import x.ui.history
import x.ui.observe

fn main() {
    let history = History.create(|| [], |_| UndoResult {
        reverted_entry_ids: Vec[u64].with_capacity(0),
        skipped: Vec[UndoSkip].with_capacity(0),
        restored_keyed_items: Vec[UndoRestoration].with_capacity(0),
    })
    let observation = Observation.create(|_| [])
    let bridge = AgentBridge.create(AgentHost {
        snapshot: || "[]",
        query: |request: String| request,
        act: |request: String| request,
        observe: observation,
        history: history,
    })
    assert_eq(bridge.snapshot(), "[]")
    assert_eq(bridge.query("{}"), "{}")
    assert_eq(bridge.act("{}"), "{}")
    assert_eq(bridge.commands(""), "{\"commands\":[]}")
    assert_eq(bridge.observe(0).len, 0)
    let UndoResult { turn_id: turn, reverted_entry_ids: reverted, skipped: skipped, restored_keyed_items: restored } = bridge.history().undo_source(.Agent)
    assert_eq(turn, 0)
    assert_eq(reverted.len(), 0)
    reverted.destroy()
    skipped.destroy()
    restored.destroy()

    let commands = CommandRegistry.create()
    let enabled = Controller[bool].create(true, None, None)
    assert(commands.add(Command {
        id: "save", label: "Save editor", scope: 7, shortcut: "Cmd+S",
        read: || CommandState { enabled: enabled.value() },
        invoke: |_| true,
    }))
    let scopes: [1]u64 = [7]
    assert(!commands.dispatch_shortcut("Cmd+S", []))
    assert(commands.dispatch_shortcut("Cmd+S", scopes[0..1]))
    assert(commands.dispatch_shortcut("Cmd+K", scopes[0..1]) && commands.palette_open())
    let found = commands.search("EDITOR", scopes[0..1], true)
    assert_eq(found.len(), 1)
    found.destroy()
    assert(commands.invoke_palette("save", scopes[0..1]) && !commands.palette_open())
    assert(enabled.apply_change(false, ChangeMeta.programmatic(.Imperative, true)).is_ok())
    assert(!commands.dispatch_shortcut("Cmd+S", scopes[0..1]))
    commands.destroy()
    enabled.destroy()
}
)KOVA";

int run_kova(const std::filesystem::path& root, const std::filesystem::path& compiler) {
    using namespace kova::ui_tool;
    namespace fs = std::filesystem;
    const ScratchDirectory fixture;
    const auto relative = fs::path("x") / "ui";
    const auto modules = fixture.path() / relative;
    fs::create_directories(modules);
    for (const auto file : {"agent.kova", "command_reg.kova", "controller.kova", "effects.kova", "history.kova", "observe.kova"})
        fs::copy_file(root / relative / file, modules / file);
    write_file(fixture.path() / "main.kova", kova_program);
    const auto result = run_process(compiler, {"run", "main.kova"}, fixture.path());
    if (result.status != 0) std::cerr << result.out << result.err;
    return result.status == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--kova") return run_kova(argv[2], argv[3]);
        stale_handles_and_authentication();
        semantic_resolution();
        same_row_and_virtual_query();
        private_confirmation();
        cancelled_secret_step_is_not_committed();
        preflight_and_reveal();
        approval_drift_and_partial_turns();
        a_pending_approval_is_single_flight();
        closed_query_drops_retired_refs();
        closed_virtual_probe_keeps_live_refs();
        open_virtual_list_probes_closed_descendants();
        cross_thread_commit_callback();
        editing_guard_is_rechecked_at_controller_entry();
        committed_postcondition_and_simulator();
        host_read_failures_are_contained();
        undo_preserves_human_edits();
        undo_drift_and_keyed_removal();
        failed_undo_retries_original_baseline();
        reveal_and_snapshot_limits();
        ascii_fastpath_and_unicode_word_boundary_parity();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
