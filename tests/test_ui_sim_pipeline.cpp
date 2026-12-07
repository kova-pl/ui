#include "kova/ui/sim_window.hpp"
#include "kova/ui/workbench.hpp"

#include "evidence.hpp"
#include "settings_suite.hpp"

#include "kova/common/json.hpp"
#include "kova/view_backend/agent_schema.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <new>
#include <semaphore>
#include <source_location>
#include <sstream>
#include <thread>
#include <utility>
#if defined(_WIN32)
#include <malloc.h>
#endif

namespace {

thread_local bool count_allocations = false;
thread_local size_t observed_allocations = 0;
thread_local bool fail_next_allocation = false;

void observe_allocation() {
    if (std::exchange(fail_next_allocation, false)) throw std::bad_alloc();
    if (count_allocations) ++observed_allocations;
}

void free_aligned(void* p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}

} // namespace

// Count ordinary and PMR heap allocations independently of the pipeline's
// frame storage counter. These replacements only affect this executable.
void* operator new(size_t size) {
    observe_allocation();
    if (auto* p = std::malloc(size == 0 ? 1 : size)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

void* operator new(size_t size, std::align_val_t alignment) {
    observe_allocation();
    const auto align = static_cast<size_t>(alignment);
    size = std::max(size, size_t{1});
#if defined(_WIN32)
    if (auto* p = _aligned_malloc(size, align)) return p;
#else
    void* p = nullptr;
    if (posix_memalign(&p, std::max(align, sizeof(void*)), size) == 0) return p;
#endif
    throw std::bad_alloc();
}
void* operator new[](size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
void operator delete(void* p, std::align_val_t) noexcept { free_aligned(p); }
void operator delete[](void* p, std::align_val_t) noexcept { free_aligned(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { free_aligned(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { free_aligned(p); }

namespace {

using namespace kova::ui;
using namespace kova::view_backend;
using kova::common::Json;
using kova::common::JsonReader;
using enum CodecId;
using enum DirtyTier;
using enum MountOpcode;

std::vector<kova::conformance::CaseResult> case_results;

void record_case(std::string_view id, std::string approval,
                 size_t mount_ops = 0, size_t relayout_nodes = 0) {
    case_results.push_back({
        .case_id = std::string(id),
        .status = "pass",
        .approval = std::move(approval),
        .mount_ops = mount_ops,
        .relayout_nodes = relayout_nodes,
    });
}

void check(bool condition, std::string_view message = "check failed",
           std::source_location at = std::source_location::current()) {
    if (condition) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << message << '\n';
    std::exit(EXIT_FAILURE);
}

struct Fixture {
    std::shared_ptr<std::string> bytes;
    Json json;
};

Fixture load_fixture(std::string_view name) {
    Fixture fixture;
    fixture.bytes = std::make_shared<std::string>();
    std::ifstream input(std::string(KOVA_SOURCE_DIR) + "/conformance/fixtures/" + std::string(name));
    fixture.bytes->assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    check(!fixture.bytes->empty(), "fixture is missing");
    fixture.json = JsonReader(*fixture.bytes).read();
    return fixture;
}

std::string quote_json(std::string_view text) {
    constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (const unsigned char ch : text) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    out += "\\u00";
                    out += hex[ch >> 4];
                    out += hex[ch & 15];
                } else {
                    out += static_cast<char>(ch);
                }
        }
    }
    return out + '"';
}

bool omitted(std::string_view key, std::initializer_list<std::string_view> keys) {
    return std::ranges::find(keys, key) != keys.end();
}

std::string normalized_json(const Json& value, std::initializer_list<std::string_view> omit = {}) {
    if (const auto* flag = std::get_if<bool>(&value.value)) return *flag ? "true" : "false";
    if (const auto* number = std::get_if<Json::Number>(&value.value)) return std::string(number->text);
    if (const auto* text = std::get_if<std::string>(&value.value)) return quote_json(*text);
    if (const auto* array = std::get_if<Json::Array>(&value.value)) {
        std::string out = "[";
        for (const auto& item : *array) {
            if (out.size() > 1) out += ',';
            out += normalized_json(item);
        }
        return out + ']';
    }
    if (const auto* object = std::get_if<Json::Object>(&value.value)) {
        std::string out = "{";
        for (const auto& [key, member] : *object) {
            if (omitted(key, omit)) continue;
            if (out.size() > 1) out += ',';
            out += quote_json(key) + ':' + normalized_json(member);
        }
        return out + '}';
    }
    return "null";
}

void check_semantic(const Json& actual, const Json& expected,
                    std::initializer_list<std::string_view> omit = {}) {
    const auto actual_text = normalized_json(actual, omit);
    const auto expected_text = normalized_json(expected, omit);
    if (actual_text == expected_text) return;
    std::cerr << "expected " << expected_text << "\nactual   " << actual_text << '\n';
    check(false, "semantic fixture mismatch");
}

size_t count_ops(const MountBatch& batch, MountOpcode opcode) {
    size_t count = 0;
    for (uint32_t i = 0; i < batch.size(); ++i) {
        if (batch.op(i).opcode == static_cast<uint8_t>(opcode)) ++count;
    }
    return count;
}

std::vector<NodeId> children(const LayoutPipeline& layout, NodeId parent) {
    std::vector<NodeId> result;
    for (NodeId id = layout.node(parent).first_child; id != kNoNode; id = layout.node(id).next_sibling) {
        result.push_back(id);
    }
    return result;
}

NodeSpec box(float w, float h) {
    NodeSpec n;
    n.style.width = w;
    n.style.height = h;
    return n;
}

NodeSpec text(std::string name) {
    NodeSpec n;
    n.primitive = PrimitiveKind::Text;
    n.text = std::move(name);
    return n;
}

Literal f32(float f) { return {F32, std::bit_cast<uint32_t>(f), {}}; }
Literal word(std::string_view text) { return {GermanString24, 0, std::string(text)}; }
Literal flag(bool value) { return {Bool, value, {}}; }
Literal integer(uint32_t value) { return {U32, value, {}}; }

ExprInstruction constant(CodecId codec, uint64_t bits) { return {ExprOp::Literal, {codec, bits, {}}, 0}; }

struct Reply {
    explicit Reply(std::string message) : wire(std::move(message)), json(JsonReader(wire).read()) {}
    Reply(const Reply&) = delete;
    Reply& operator=(const Reply&) = delete;

    [[nodiscard]] const Json& at(std::string_view key) const { return json.at(key); }
    [[nodiscard]] const Json::Array& items() const { return json.items(); }
    [[nodiscard]] std::string code() const {
        return json.at("failed_step").at("code").text();
    }

    std::string wire;
    Json json;
};

const Json* entry_with_label(const Reply& reply, std::string_view label) {
    for (const auto& entry : reply.items()) {
        if (entry.at("label").text() == label) return &entry;
    }
    return nullptr;
}

const Json::Array& query_entries(const Reply& reply) { return reply.at("entries").items(); }

void check_snapshot_fixture(const Reply& actual, const Fixture& expected) {
    const auto& expected_entries = expected.json.at("entries").items();
    const auto& actual_entries = actual.items();
    check(actual_entries.size() == expected_entries.size(), "snapshot entry count differs from fixture");
    for (size_t i = 0; i < expected_entries.size(); ++i)
        check_semantic(actual_entries[i], expected_entries[i], {"ref"});
}

std::string agent_ref(AgentHandle handle) { return "c" + std::to_string(handle.generation); }

ViewNode descriptor_node(uint32_t slot, PrimitiveKind primitive = PrimitiveKind::View) {
    ViewNode node;
    node.structural_slot_id = slot;
    node.primitive = primitive;
    return node;
}

enum class ApprovalMode { Allow, Deny, Expire };

struct SimValue {
    SimWindow* sim = nullptr;
    NodeId node = kNoNode;
    CodecId codec = GermanString24;
    std::optional<Literal> value;
    std::optional<bool> is_set;
    std::optional<bool> is_open;
    bool shown = true;
    bool masked_visual = false;
    bool paint_boolean = false;
    std::optional<bool> default_boolean;
    std::string history_key = "value";
    uint64_t version = 0;
    size_t writes = 0;
    std::function<void()> after_write;

    [[nodiscard]] AgentState read() const {
        return {.value = value, .is_set = is_set, .is_open = is_open, .shown = shown, .version = version};
    }

    void refresh() const {
        if (!sim || node == kNoNode) return;
        if (paint_boolean) {
            auto style = sim->layout().node(node).style;
            style.paint.bg = value && value->bits ? 0xff3f8f6b : 0xff30353b;
            sim->set_style(node, style);
        } else if (masked_visual) {
            sim->set_text(node, "••••••••");
        } else if (value && value->codec_id == GermanString24) {
            sim->set_text(node, value->text);
        }
    }

    AgentDispatch dispatch(const AgentInvocation& call) {
        check(call.change.source == ChangeSource::Agent && call.change.committed);
        check(call.expected_version == version);
        ++writes;
        ++version;
        if (call.action == "clear") {
            value.reset();
            if (is_set) *is_set = false;
        } else {
            check(call.args.size() == 1 && call.args.front().codec_id == codec);
            value = call.args.front();
            if (is_set) *is_set = true;
        }
        if (after_write && call.change.reason != ChangeReason::Restore) after_write();
        refresh();
        if (sim && node != kNoNode) (void)sim->commit();
        return {.committed = true};
    }

    AgentMount mount(uint32_t template_id, uint32_t slot, std::optional<AgentHandle> parent = {},
                     std::string key = {}) {
        return {
            .template_id = template_id,
            .structural_slot_id = slot,
            .parent = parent,
            .key = std::move(key),
            .read = [this] { return read(); },
            .default_boolean = default_boolean,
            .value_codec = codec,
            .dispatch = [this](const AgentInvocation& call, std::stop_token) { return dispatch(call); },
            .history_key = history_key,
        };
    }
};

struct SimButton {
    SimWindow* sim = nullptr;
    uint64_t version = 0;
    bool shown = true;
    std::string text;
    std::function<void(const AgentInvocation&)> press;

    [[nodiscard]] AgentState read() const {
        return {.button_text = text, .shown = shown, .version = version};
    }

    AgentDispatch dispatch(const AgentInvocation& call) {
        check(call.change.source == ChangeSource::Agent && call.change.committed);
        check(call.expected_version == version);
        ++version;
        if (press) press(call);
        if (sim) (void)sim->commit();
        return {.committed = true};
    }

    AgentMount mount(uint32_t template_id, uint32_t slot, std::optional<AgentHandle> parent = {},
                     std::string key = {}) {
        return {
            .template_id = template_id,
            .structural_slot_id = slot,
            .parent = parent,
            .key = std::move(key),
            .read = [this] { return read(); },
            .dispatch = [this](const AgentInvocation& call, std::stop_token) { return dispatch(call); },
        };
    }
};

struct SimDisclosure {
    bool open = false;
    bool shown = true;
    uint64_t version = 0;
    size_t openings = 0;

    [[nodiscard]] AgentState read() const {
        return {.is_open = open, .shown = shown, .version = version};
    }

    void set_open(bool value) {
        if (open == value) return;
        open = value;
        ++version;
    }

    AgentMount mount(uint32_t template_id, uint32_t slot, std::optional<AgentHandle> parent = {},
                     std::string key = {}) {
        return {
            .template_id = template_id,
            .structural_slot_id = slot,
            .parent = parent,
            .key = std::move(key),
            .read = [this] { return read(); },
            .disclose = [this](const AgentInvocation& call) {
                check(call.reveal && call.change.source == ChangeSource::Agent);
                check(call.expected_version == version && !open);
                open = true;
                ++version;
                ++openings;
                const auto opened_at = version;
                return [this, opened_at] {
                    if (!open || version != opened_at) return;
                    open = false;
                    ++version;
                };
            },
        };
    }
};

struct AgentLifecycleFixture {
    explicit AgentLifecycleFixture(bool confirm = false) {
        ViewNode node;
        node.structural_slot_id = 1;
        unit.view_id = 91;
        unit.templates = {{0, {node}}};
        agent_descriptor.template_id = 0;
        agent_descriptor.structural_slot_id = 1;
        agent_descriptor.component_kind = "button";
        agent_descriptor.label = "Lifecycle action";
        agent_descriptor.policy_kind = confirm ? AgentPolicy::Confirm : AgentPolicy::Allow;
        agent_descriptor.confirmation_prompt = confirm ? "Run the lifecycle action?" : "";
        agent_descriptor.origin = AgentValueOrigin::Public;
        unit.agent_descriptors.push_back(agent_descriptor);
        unit.callback_imports.push_back({1, 1, CallbackRole::AgentActionEntry, true, "press"});
        unit.agent_descriptors.back().actions.push_back({"press", 0, {}});
        sidecar = generate_view_hir_agent_sidecar(serialize_view_hir_json(unit));
    }

    void attach() {
        AgentHost host;
        host.allow = [this](const AgentInvocation&, std::string_view, AgentHost::Time, std::stop_token) {
            if (during_approval) during_approval();
            return AgentDecision::Allow;
        };
        sim.attach_agent(unit, sidecar, std::move(host));
    }

    AgentMount binding() {
        return {
            .template_id = 0,
            .structural_slot_id = 1,
            .read = [this] {
                return AgentState{.button_text = "Run", .shown = true, .version = state_version};
            },
            .dispatch = [this](const AgentInvocation&, std::stop_token) {
                ++dispatches;
                ++state_version;
                if (during_dispatch) during_dispatch();
                return AgentDispatch{.committed = true};
            },
        };
    }

    AgentHandle mount() { return sim.mount_agent(binding()); }

    SimWindow sim{{320, 200}};
    ViewHirUnit unit;
    AgentNodeDescriptor agent_descriptor;
    std::string sidecar;
    uint64_t state_version = 0;
    size_t dispatches = 0;
    std::function<void()> during_approval;
    std::function<void()> during_dispatch;
};

class SettingsPage {
public:
    static constexpr uint32_t main_template = 1;
    static constexpr uint32_t row_template = 2;
    static constexpr uint32_t tabs_slot = 1;
    static constexpr uint32_t project_slot = 2;
    static constexpr uint32_t token_slot = 3;
    static constexpr uint32_t billing_slot = 4;
    static constexpr uint32_t reset_slot = 5;
    static constexpr uint32_t list_slot = 6;
    static constexpr uint32_t delivery_slot = 7;
    static constexpr uint32_t save_slot = 8;
    static constexpr uint32_t email_slot = 9;
    static constexpr uint32_t digest_slot = 10;
    static constexpr uint32_t inapp_slot = 11;
    static constexpr uint32_t weekly_slot = 12;
    static constexpr uint32_t hidden_slot = 13;
    static constexpr uint32_t recovery_slot = 14;
    static constexpr uint32_t general_panel_slot = 15;
    static constexpr uint32_t members_panel_slot = 16;
    static constexpr uint32_t notifications_panel_slot = 17;
    static constexpr uint32_t email_panel_slot = 18;
    static constexpr uint32_t row_name_slot = 1;
    static constexpr uint32_t row_role_slot = 2;
    static constexpr uint32_t row_menu_slot = 3;
    static constexpr uint32_t row_delete_slot = 4;
    static constexpr uint32_t row_each_slot = 100;

    explicit SettingsPage(ApprovalMode mode) : approval_mode(mode) {
        build_hir();
        build_visual();
        bind_state();
    }

    SimWindow sim{{900, 700}};
    ApprovalMode approval_mode = ApprovalMode::Allow;
    AgentHost::Time monotonic{};
    std::string last_prompt;
    size_t approvals = 0;
    size_t reveal_approvals = 0;
    bool human_confirmed = false;
    std::function<void()> during_approval;

    SimValue tabs;
    SimValue project;
    SimValue token;
    SimValue billing;
    SimButton reset;
    SimButton save;
    SimValue email_switch;
    SimValue inapp_switch;
    SimValue weekly_digest;
    SimDisclosure delivery;
    SimDisclosure digest;
    SimDisclosure mateo_menu;
    SimDisclosure general_panel;
    SimDisclosure members_panel;
    SimDisclosure notifications_panel;
    SimDisclosure email_panel;
    SimValue priya_name;
    SimValue priya_role;
    SimValue mateo_name;
    SimButton mateo_delete;

    AgentHandle tabs_handle{}, project_handle{}, token_handle{}, billing_handle{}, reset_handle{},
        list_handle{}, delivery_handle{}, save_handle{}, email_handle{}, digest_handle{},
        inapp_handle{}, weekly_handle{}, priya_name_handle{}, priya_role_handle{},
        mateo_name_handle{}, mateo_menu_handle{}, mateo_delete_handle{},
        general_panel_handle{}, members_panel_handle{}, notifications_panel_handle{},
        email_panel_handle{};

    size_t member_count = 24;
    bool mateo_present = true;
    bool saved = false;
    uint64_t list_version = 0;
    std::string active_tab = "general";

    void edit_project_human(std::string_view value) {
        const auto previous = project.value;
        project.value = word(value);
        ++project.version;
        project.refresh();
        (void)sim.commit();
        sim.record_agent_change(project_handle, previous, project.value,
                                {ChangeSource::Keyboard, ChangeReason::InputChange, true});
    }

    void activate(std::string_view tab) {
        if (active_tab == tab) return;
        active_tab = std::string(tab);
        tabs.value = word(tab);
        ++tabs.version;
        general_panel.set_open(active_tab == "general");
        members_panel.set_open(active_tab == "members");
        notifications_panel.set_open(active_tab == "notifications");
        if (active_tab != "notifications") email_panel.set_open(false);
    }

    void settle_removed_rows() {
        if (!mateo_present) unmount_mateo_row();
    }

    AgentMount project_mount() {
        return project.mount(main_template, project_slot, tabs_handle);
    }

private:
    ViewHirUnit hir;
    std::string sidecar;
    NodeId root_node = kNoNode;
    NodeId project_node = kNoNode;
    NodeId token_node = kNoNode;
    NodeId billing_node = kNoNode;
    NodeId weekly_node = kNoNode;
    NodeId priya_node = kNoNode;
    NodeId mateo_node = kNoNode;

    static constexpr std::array<std::string_view, 24> member_names{{
        "Ada Li", "Rafael Kim", "Leila Chen", "Omar Ali", "Mia Tan", "Noah Singh",
        "Elena Park", "Jules Martin", "Inez Wu", "Dario Costa", "Priya Shah", "Nia Jones",
        "Arun Mehta", "Sofia Reed", "Amir Khan", "Luz Vega", "Zoe Lin", "Tess Novak",
        "Ken Ito", "Hana Mori", "Idris Cole", "Sam Rivera", "Lena Silva", "Mateo Cruz",
    }};

    static AgentValueDomain text_domain() {
        return {.kind = AgentDomainKind::Text};
    }

    static AgentValueDomain bool_domain() {
        return {.kind = AgentDomainKind::Bool};
    }

    void build_hir() {
        ViewTemplate main;
        main.template_id = main_template;
        main.nodes.reserve(email_panel_slot);
        for (uint32_t slot = 1; slot <= email_panel_slot; ++slot)
            main.nodes.push_back(descriptor_node(slot));
        main.nodes[list_slot - 1].children.push_back({
            .kind = ChildKind::Each,
            .index = row_template,
            .else_template = kNoIndex,
            .structural_slot_id = row_each_slot,
            .expression = {constant(U32, member_names.size())},
        });
        main.nodes[hidden_slot - 1].children.push_back({
            .kind = ChildKind::Node,
            .index = recovery_slot - 1,
            .structural_slot_id = recovery_slot,
        });

        ViewTemplate row;
        row.template_id = row_template;
        row.nodes = {
            descriptor_node(row_name_slot, PrimitiveKind::Text),
            descriptor_node(row_role_slot, PrimitiveKind::Input),
            descriptor_node(row_menu_slot),
            descriptor_node(row_delete_slot),
        };
        row.nodes[row_menu_slot - 1].children.push_back({
            .kind = ChildKind::Node,
            .index = row_delete_slot - 1,
            .structural_slot_id = row_delete_slot,
        });
        hir.view_id = 77;
        hir.templates = {std::move(main), std::move(row)};

        const auto add = [&](uint32_t template_id, uint32_t slot, std::string kind, std::string label,
                             AgentPolicy policy, std::vector<std::string> chain = {},
                             AgentValueDomain domain = {}, AgentValueOrigin origin = AgentValueOrigin::Public,
                             uint8_t flags = 0, std::string prompt = {}) -> AgentNodeDescriptor& {
            auto& descriptor = hir.agent_descriptors.emplace_back();
            descriptor.template_id = template_id;
            descriptor.structural_slot_id = slot;
            descriptor.component_kind = std::move(kind);
            descriptor.label = std::move(label);
            descriptor.section_chain = std::move(chain);
            descriptor.value_domain = std::move(domain);
            descriptor.policy_kind = policy;
            descriptor.confirmation_prompt = std::move(prompt);
            descriptor.origin = origin;
            descriptor.agent_flags = flags;
            return descriptor;
        };
        const auto action = [&](AgentNodeDescriptor& descriptor, std::string name,
                                std::vector<CodecId> args = {}) {
            const auto index = static_cast<uint32_t>(hir.callback_imports.size());
            hir.callback_imports.push_back({uint64_t(index) + 1, uint64_t(index) + 1001,
                                            CallbackRole::AgentActionEntry, true, name});
            descriptor.actions.push_back({std::move(name), index, std::move(args)});
        };

        auto tabs_domain = AgentValueDomain{
            .kind = AgentDomainKind::ClosedItems,
            .items = {{std::string("general"), "General"},
                      {std::string("members"), "Members"},
                      {std::string("notifications"), "Notifications"}},
        };
        auto& tabs_descriptor = add(main_template, tabs_slot, "tabs", "Settings", AgentPolicy::Allow, {},
                                    std::move(tabs_domain), AgentValueOrigin::Public, FLAG_CLOSED_DOMAIN);
        action(tabs_descriptor, "set_value", {GermanString24});

        auto& project_descriptor = add(main_template, project_slot, "input", "Project name",
                                       AgentPolicy::Allow, {"General"}, text_domain());
        action(project_descriptor, "set_value", {GermanString24});

        auto& token_descriptor = add(main_template, token_slot, "input", "API token",
                                     AgentPolicy::Secret, {"General"}, text_domain(),
                                     AgentValueOrigin::Sensitive);
        action(token_descriptor, "set_value", {GermanString24});
        action(token_descriptor, "clear");

        auto& billing_descriptor = add(main_template, billing_slot, "input", "Billing email",
                                       AgentPolicy::Redact, {"General"}, text_domain());
        action(billing_descriptor, "set_value", {GermanString24});

        (void)add(main_template, reset_slot, "button", "Reset project", AgentPolicy::Deny, {"General"});

        auto& list_descriptor = add(main_template, list_slot, "list", "Member list", AgentPolicy::Allow,
                                    {"Members"}, {}, AgentValueOrigin::Public, FLAG_VIRTUAL_SOURCE);
        action(list_descriptor, "restore", {GermanString24});

        auto& delivery_descriptor = add(main_template, delivery_slot, "accordion", "Delivery",
                                        AgentPolicy::Allow, {"Notifications"}, {},
                                        AgentValueOrigin::Public, FLAG_REVEALS_CHILDREN);
        action(delivery_descriptor, "open");

        auto& save_descriptor = add(main_template, save_slot, "button", "Save settings",
                                    AgentPolicy::Allow, {"Notifications"});
        action(save_descriptor, "press");

        auto& email_descriptor = add(main_template, email_slot, "switch", "Deployment alerts",
                                     AgentPolicy::Allow, {"Notifications", "Delivery", "Email"},
                                     bool_domain());
        action(email_descriptor, "set_value", {Bool});

        auto& digest_descriptor = add(main_template, digest_slot, "collapsible", "Digest",
                                      AgentPolicy::Allow, {"Notifications", "Delivery", "Email"},
                                      {}, AgentValueOrigin::Public, FLAG_REVEALS_CHILDREN);
        action(digest_descriptor, "open");

        auto& inapp_descriptor = add(main_template, inapp_slot, "switch", "Deployment alerts",
                                     AgentPolicy::Allow, {"Notifications", "Delivery", "In-app"},
                                     bool_domain());
        action(inapp_descriptor, "set_value", {Bool});

        auto& weekly_descriptor = add(main_template, weekly_slot, "switch", "Weekly digest",
                                      AgentPolicy::Allow,
                                      {"Notifications", "Delivery", "Email", "Digest"}, bool_domain());
        action(weekly_descriptor, "set_value", {Bool});

        (void)add(main_template, hidden_slot, "section", "Recovery codes", AgentPolicy::Hidden,
                  {"General"});
        (void)add(main_template, recovery_slot, "text", "Recovery code", AgentPolicy::Allow,
                  {"General"}, text_domain());

        (void)add(main_template, general_panel_slot, "Field", "General", AgentPolicy::Allow, {},
                  {}, AgentValueOrigin::Public, FLAG_REVEALS_CHILDREN);
        (void)add(main_template, members_panel_slot, "Field", "Members", AgentPolicy::Allow, {},
                  {}, AgentValueOrigin::Public, FLAG_REVEALS_CHILDREN);
        (void)add(main_template, notifications_panel_slot, "Field", "Notifications", AgentPolicy::Allow, {},
                  {}, AgentValueOrigin::Public, FLAG_REVEALS_CHILDREN);
        (void)add(main_template, email_panel_slot, "Field", "Email", AgentPolicy::Allow,
                  {"Notifications", "Delivery"}, {}, AgentValueOrigin::Public, FLAG_REVEALS_CHILDREN);

        (void)add(row_template, row_name_slot, "text", "Member name",
                  AgentPolicy::Allow, {"Members"}, text_domain());

        auto role_domain = AgentValueDomain{
            .kind = AgentDomainKind::ClosedItems,
            .items = {{std::string("owner"), "Owner"},
                      {std::string("admin"), "Admin"},
                      {std::string("member"), "Member"}},
        };
        auto& role_descriptor = add(row_template, row_role_slot, "select", "Member role",
                                    AgentPolicy::Allow, {"Members"}, std::move(role_domain),
                                    AgentValueOrigin::Public, FLAG_CLOSED_DOMAIN);
        role_descriptor.row_text_slot = row_name_slot;
        action(role_descriptor, "set_value", {GermanString24});

        auto& menu_descriptor = add(row_template, row_menu_slot, "menu", "Member actions",
                                    AgentPolicy::Allow, {"Members", "Member actions"}, {},
                                    AgentValueOrigin::Public, FLAG_REVEALS_CHILDREN);
        menu_descriptor.row_text_slot = row_name_slot;
        action(menu_descriptor, "open");

        auto& delete_descriptor = add(row_template, row_delete_slot, "button", "Delete member",
                                      AgentPolicy::Confirm, {"Members", "Member actions"}, {},
                                      AgentValueOrigin::Public, 0, "Delete this project member?");
        delete_descriptor.row_text_slot = row_name_slot;
        action(delete_descriptor, "press");

        sidecar = generate_view_hir_agent_sidecar(serialize_view_hir_json(hir));
    }

    void build_visual() {
        root_node = sim.create_node(kNoNode, box(880, 680));
        project_node = sim.create_node(root_node, text_node("Project name", "Kova UI"));
        token_node = sim.create_node(root_node, text_node("API token", "••••••••"));
        billing_node = sim.create_node(root_node, text_node("Billing email", "••••••••"));

        NodeSpec reset_spec = box(320, 28);
        reset_spec.role = Role::Button;
        reset_spec.name = "Reset project";
        (void)sim.create_node(root_node, reset_spec);

        priya_node = sim.create_node(root_node, text_node("Priya Shah", "Priya Shah"));
        mateo_node = sim.create_node(root_node, text_node("Mateo Cruz", "Mateo Cruz"));
        weekly_node = sim.create_node(root_node, switch_node("Weekly digest", false));
        (void)sim.create_node(root_node, switch_node("Deployment alerts", true));
        (void)sim.create_node(root_node, switch_node("Deployment alerts", false));
        NodeSpec save_spec = box(320, 28);
        save_spec.role = Role::Button;
        save_spec.name = "Save settings";
        (void)sim.create_node(root_node, save_spec);
        (void)sim.commit();
    }

    static NodeSpec text_node(std::string name, std::string value) {
        NodeSpec spec = box(320, 28);
        spec.primitive = PrimitiveKind::Input;
        spec.role = Role::TextBox;
        spec.name = std::move(name);
        spec.text = std::move(value);
        return spec;
    }

    static NodeSpec switch_node(std::string name, bool on) {
        NodeSpec spec = box(320, 28);
        spec.role = Role::Button;
        spec.name = std::move(name);
        spec.style.repaint_boundary = true;
        spec.style.paint.bg = on ? 0xff3f8f6b : 0xff30353b;
        return spec;
    }

    void bind_state() {
        tabs = {.sim = &sim, .codec = GermanString24, .value = word("general"),
                .after_write = [this] { activate(tabs.value->text); }};
        project = {.sim = &sim, .node = project_node, .value = word("Kova UI")};
        token = {.sim = &sim, .node = token_node, .value = word("fixture-token-initial"),
                 .is_set = true, .masked_visual = true};
        billing = {.sim = &sim, .node = billing_node, .value = word("billing@example.invalid"),
                   .is_set = true, .masked_visual = true};
        email_switch = {.sim = &sim, .codec = Bool, .value = flag(true), .paint_boolean = true,
                        .default_boolean = true, .history_key = "checked"};
        inapp_switch = {.sim = &sim, .codec = Bool, .value = flag(false), .paint_boolean = true,
                        .default_boolean = false, .history_key = "checked"};
        weekly_digest = {.sim = &sim, .node = weekly_node, .codec = Bool, .value = flag(false),
                         .paint_boolean = true, .default_boolean = false, .history_key = "checked",
                         .after_write = [this] { activate("notifications"); }};
        general_panel.open = true;
        delivery.open = true;
        mateo_delete.press = [this](const AgentInvocation& call) {
            if (!mateo_present) return;
            mateo_present = false;
            --member_count;
            ++list_version;
            mateo_name.shown = false;
            mateo_menu.shown = false;
            mateo_delete.shown = false;
            sim.record_agent_removal(mateo_name_handle, list_handle, call.change);
        };
        save.press = [this](const AgentInvocation&) { saved = true; };
        project.after_write = [this] { activate("general"); };
        token.after_write = [this] { activate("general"); };
        billing.after_write = [this] { activate("general"); };

        AgentHost host;
        host.allow = [this](const AgentInvocation& call, std::string_view prompt,
                            AgentHost::Time deadline, std::stop_token) {
            check(deadline > monotonic);
            if (call.reveal) {
                ++reveal_approvals;
                return AgentDecision::Allow;
            }
            ++approvals;
            last_prompt = std::string(prompt);
            if (during_approval) during_approval();
            if (approval_mode == ApprovalMode::Deny) return AgentDecision::Deny;
            if (approval_mode == ApprovalMode::Expire) {
                monotonic = deadline;
                return AgentDecision::Allow;
            }
            human_confirmed = true;
            return AgentDecision::Allow;
        };
        host.monotonic_now = [this] { return monotonic; };
        sim.attach_agent(hir, sidecar, std::move(host));

        tabs_handle = sim.mount_agent(tabs.mount(main_template, tabs_slot));
        general_panel_handle = sim.mount_agent(
            general_panel.mount(main_template, general_panel_slot));
        project_handle = sim.mount_agent(project.mount(main_template, project_slot, general_panel_handle));
        token_handle = sim.mount_agent(token.mount(main_template, token_slot, general_panel_handle));
        billing_handle = sim.mount_agent(billing.mount(main_template, billing_slot, general_panel_handle));
        reset.sim = &sim;
        reset.text = "Reset project";
        reset_handle = sim.mount_agent(reset.mount(main_template, reset_slot, general_panel_handle));

        members_panel_handle = sim.mount_agent(
            members_panel.mount(main_template, members_panel_slot));
        list_handle = sim.mount_agent({
            .template_id = main_template,
            .structural_slot_id = list_slot,
            .parent = members_panel_handle,
            .read = [this] { return AgentState{.shown = true, .version = list_version}; },
            .virtual_page = [this](size_t from, size_t limit) {
                AgentVirtualPage page;
                const auto end = std::min(member_names.size(), from + limit);
                for (size_t i = from; i < end; ++i) {
                    if (member_names[i] == "Mateo Cruz" && !mateo_present) continue;
                    AgentVirtualRow row{row_template, row_name_slot, std::string(member_names[i]), {}};
                    if (i == 10) row.mounted = priya_name_handle;
                    if (i == 23) row.mounted = mateo_name_handle;
                    page.rows.push_back(std::move(row));
                }
                if (end < member_names.size()) page.from = end;
                return page;
            },
            .dispatch = [this](const AgentInvocation& call, std::stop_token) {
                if (call.action != "restore" || mateo_present || call.args.size() != 1 ||
                    call.args[0].text != "m24")
                    return AgentDispatch{.committed = false, .error = "unsupported restore"};
                unmount_mateo_row();
                mateo_present = true;
                ++member_count;
                ++list_version;
                mateo_name.shown = true;
                mateo_menu.shown = true;
                mateo_delete.shown = true;
                mateo_menu.set_open(false);
                mount_mateo_row();
                return AgentDispatch{.committed = true, .restored = mateo_name_handle};
            },
        });

        priya_name = {.sim = &sim, .node = priya_node, .value = word("Priya Shah")};
        priya_role = {.sim = &sim, .value = word("member"),
                      .after_write = [this] { activate("members"); }};
        mateo_name = {.sim = &sim, .node = mateo_node, .value = word("Mateo Cruz")};
        priya_name_handle = sim.mount_agent(priya_name.mount(row_template, row_name_slot, list_handle, "m11"));
        priya_role_handle = sim.mount_agent(priya_role.mount(row_template, row_role_slot, list_handle, "m11"));
        mateo_delete.sim = &sim;
        mateo_delete.text = "Delete member";
        mount_mateo_row();

        notifications_panel_handle = sim.mount_agent(
            notifications_panel.mount(main_template, notifications_panel_slot));
        delivery_handle = sim.mount_agent(
            delivery.mount(main_template, delivery_slot, notifications_panel_handle));
        email_panel_handle = sim.mount_agent(email_panel.mount(main_template, email_panel_slot, delivery_handle));
        email_handle = sim.mount_agent(email_switch.mount(main_template, email_slot, email_panel_handle));
        digest_handle = sim.mount_agent(digest.mount(main_template, digest_slot, email_panel_handle));
        weekly_handle = sim.mount_agent(weekly_digest.mount(main_template, weekly_slot, digest_handle));
        inapp_handle = sim.mount_agent(inapp_switch.mount(main_template, inapp_slot, delivery_handle));
        save.sim = &sim;
        save.text = "Save settings";
        save_handle = sim.mount_agent(save.mount(main_template, save_slot, notifications_panel_handle));
    }

    void unmount_mateo_row() {
        if (mateo_name_handle.generation != 0) (void)sim.unmount_agent(mateo_name_handle);
        if (mateo_menu_handle.generation != 0) (void)sim.unmount_agent(mateo_menu_handle);
        if (mateo_delete_handle.generation != 0) (void)sim.unmount_agent(mateo_delete_handle);
    }

    void mount_mateo_row() {
        mateo_name_handle = sim.mount_agent(
            mateo_name.mount(row_template, row_name_slot, list_handle, "m24"));
        mateo_menu_handle = sim.mount_agent(
            mateo_menu.mount(row_template, row_menu_slot, list_handle, "m24"));
        mateo_delete_handle = sim.mount_agent(
            mateo_delete.mount(row_template, row_delete_slot, list_handle, "m24"));
    }
};

void test_mount_abi() {
    FrameArena arena(256);
    std::string source = "GermanString24 text beyond inline capacity";
    KovaMountOp create{}, set_text{};
    create.opcode = KOVA_MOUNT_CREATE_NODE;
    create.node_id = 1;
    create.payload.create = {{0, 0}, 73, 1, 3, 0, 0, arena.copy_string("Accessible name")};
    arena.push(create);
    set_text.opcode = KOVA_MOUNT_SET_TEXT;
    set_text.node_id = 1;
    set_text.payload.text = {arena.copy_string(source), 4, 12};
    arena.push(set_text);
    source.assign("source overwritten before sealing");
    const auto batch = arena.seal();

    // Hand the bytes to an independent reader starting at an unaligned address.
    std::vector<std::byte> owned{std::byte{}};
    owned.insert(owned.end(), batch.bytes().begin(), batch.bytes().end());
    check(arena.seal().size() == 0);
    const MountBatch received{std::span<const std::byte>(owned).subspan(1)};
    check(received.header().magic == KOVA_MOUNT_MAGIC && received.size() == 2);
    check(received.op(0).payload.create.structural_slot_id == 73);
    check(received.string(received.op(0).payload.create.name) == "Accessible name");
    check(received.string(received.op(1).payload.text.text) == "GermanString24 text beyond inline capacity");
    try {
        (void)received.string({1, 2});
        check(false, "out-of-range string was accepted");
    } catch (const std::out_of_range&) {
    }
}

void test_accessibility_metadata() {
    SimWindow sim({200, 100});
    const auto root = sim.create_node(kNoNode, {});
    for (uint8_t tag = 0; tag <= static_cast<uint8_t>(Role::Paragraph); ++tag) {
        const auto role = static_cast<Role>(tag);
        check(valid_role(role) && !role_name(role).empty());
        sim.create_node(root, {.role = role});
    }
    for (uint8_t level : {0, 7}) {
        try {
            sim.create_node(root, {.role = Role::Heading, .accessibility = {level, {}}});
            check(false, "invalid heading level was accepted");
        } catch (const std::invalid_argument&) {
        }
    }
    const auto heading = sim.create_node(root, {.role = Role::Heading,
        .accessibility = {6, "Chapter title"}});
    const auto batch = sim.commit();
    bool found = false;
    for (uint32_t i = 0; i < batch.size(); ++i) {
        const auto op = batch.op(i);
        if (op.opcode != KOVA_MOUNT_CREATE_NODE || op.node_id != heading) continue;
        const auto metadata = mount_accessibility(batch, op.payload.create);
        check(metadata.heading_level == 6 && metadata.role_description == "Chapter title");
        found = true;
    }
    check(found);
    const auto tree = sim.accessibility_tree_json();
    check(tree.find("\"heading_level\":6,\"role_description\":\"Chapter title\"") != std::string::npos);
}

void test_virtual_accessibility() {
    SimWindow sim({180, 100});
    const auto root = sim.create_node(kNoNode, {});
    auto scroll_spec = box(120, 60);
    scroll_spec.primitive = PrimitiveKind::Scroll;
    scroll_spec.style.margin = {.top = 10, .left = 5};
    const auto scroll = sim.create_node(root, scroll_spec);
    auto canvas_spec = box(100, 50000);
    canvas_spec.primitive = PrimitiveKind::Canvas;
    canvas_spec.style.composite.a = 2;
    canvas_spec.style.composite.tx = 3;
    size_t calls = 0, descriptors_built = 0;
    std::string value = "draft";
    canvas_spec.virtual_accessibility = [&] {
        ++calls;
        std::vector<VirtualAccessNode> nodes;
        nodes.reserve(5000);
        for (int i = 0; i < 5000; ++i) {
            constexpr Role roles[] = {Role::Heading, Role::Paragraph, Role::Text, Role::ListItem,
                                      Role::Table, Role::Cell, Role::Image};
            const auto role = roles[i % std::size(roles)];
            nodes.push_back({.stable_key = std::to_string(i), .role = role, .label = "Block",
                .value = value,
                .metadata = {role == Role::Heading ? std::optional<uint8_t>{4} : std::nullopt,
                             role == Role::Heading ? "Chapter" : ""},
                .bounds_in_surface = {2, float(i * 8), 10, 8}});
            ++descriptors_built;
        }
        return nodes;
    };
    const auto canvas = sim.create_node(scroll, std::move(canvas_spec));
    const auto editor = sim.create_node(root, {.primitive = PrimitiveKind::Input});
    sim.on(editor, EventKind::Input, [&](SimWindow&, const SimEvent& event) { value = event.text; });
    const auto batch = sim.commit();
    auto scene = OwnedMountBatch(batch).view().virtual_accessibility();
    std::vector<bool> demand;
    scene->on_activity([&](bool active) { demand.push_back(active); });
    check(!sim.assistive_tech_active() && scene->project(canvas).empty());
    for (int i = 0; i < 8; ++i) {
        sim.scroll_node(scroll, 0, 0.5f);
        sim.input_text(editor, "edited");
        sim.clock().advance(16);
        check(sim.trace_json().find("stable_key") == std::string::npos);
    }
    check(calls == 0 && descriptors_built == 0 && demand == std::vector<bool>{false});
    check(sim.hit_test(12, 11) == canvas);
    check(!sim.click_by_role(Role::Heading, "Block"));

    const auto tree = sim.accessibility_tree_json();
    check(sim.assistive_tech_active() && calls == 1 && descriptors_built == 5000);
    check(demand == std::vector<bool>{false, true});
    check(tree.find("\"stable_key\":\"0\",\"role\":\"Heading\",\"name\":\"Block\",\"value\":\"edited\","
                    "\"heading_level\":4,\"role_description\":\"Chapter\","
                    "\"bounds\":{\"x\":12,\"y\":10,\"w\":20,\"h\":4}") != std::string::npos);
    for (auto role : {"Paragraph", "Text", "ListItem", "Table", "Cell", "Image"}) {
        check(tree.find(std::string("\"role\":\"") + role + '"') != std::string::npos);
    }
    check(tree.find("\"stable_key\":\"4999\"") == std::string::npos);
    check(sim.hit_test(12, 11) == canvas);

    sim.set_assistive_tech_active(false);
    sim.scroll_node(scroll, 0, 4);
    sim.input_text(editor, "final");
    check(calls == 1 && descriptors_built == 5000 && scene->project(canvas).empty());
    const auto next = sim.accessibility_tree_json();
    check(next.find("\"stable_key\":\"0\"") == std::string::npos);
    check(next.find("\"stable_key\":\"1\",\"role\":\"Paragraph\",\"name\":\"Block\",\"value\":\"final\"") !=
          std::string::npos);
    check(demand == std::vector<bool>{false, true, false, true});

    sim.set_subtree_inactive(scroll, true);
    (void)sim.commit();
    check(sim.accessibility_tree_json().find("stable_key") == std::string::npos && calls == 2);
    sim.remove_node(scroll);
    (void)sim.commit();
    check(!scene->contains(canvas));
}

void test_owned_virtual_accessibility_clipping() {
    SimWindow sim({220, 100});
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
            .bounds_in_surface = {5, 24, 100, 30}}};
    };
    const auto canvas = sim.create_node(scroll, std::move(canvas_spec));
    const OwnedMountBatch first(sim.commit());
    sim.scroll_node(scroll, 0, 30);
    const OwnedMountBatch second(sim.last_batch());
    sim.scroll_node(scroll, 0, 60);
    const auto latest = sim.last_batch().virtual_accessibility();
    check(calls == 0 && !latest->active());

    const auto original = first.view().virtual_accessibility();
    const auto scrolled = second.view().virtual_accessibility();
    original->set_active(true);
    check(sim.assistive_tech_active() && scrolled->active() && latest->active());
    check(latest->project(canvas).empty() && calls == 1);
    const auto first_fragments = original->project(canvas);
    check(first_fragments.size() == 1 && first_fragments.front().bounds == Rect{5, 24, 100, 21},
          "the original batch must retain its clipping");
    const auto second_fragments = scrolled->project(canvas);
    check(second_fragments.size() == 1 && second_fragments.front().bounds == Rect{5, 0, 100, 24},
          "the scrolled batch must retain its clipping");
}

void test_layout_commit_retries_after_snapshot_allocation_failure() {
    LayoutPipeline layout({100, 80});
    const auto surface = layout.create_node(kNoNode, {.primitive = PrimitiveKind::Canvas,
        .virtual_accessibility = [] {
            return std::vector<VirtualAccessNode>{{.stable_key = "content", .role = Role::Text,
                .bounds_in_surface = {0, 0, 100, 20}}};
        }});
    const OwnedMountBatch original(layout.commit());
    const auto scene = original.view().virtual_accessibility();
    scene->set_active(true);

    layout.resize({60, 80});
    layout.set_name(surface, "Updated");
    layout.create_node(surface, box(10, 10));
    // The frame has reserved storage and no text shaping. The next allocation
    // belongs to the snapshot needed for the resized surface.
    fail_next_allocation = true;
    bool failed = false;
    try {
        (void)layout.commit();
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    check(failed, "expected accessibility snapshot allocation to fail");
    const auto last = layout.last_batch();
    check(std::ranges::equal(last.bytes(), original.view().bytes()) && last.virtual_accessibility() == scene,
          "a failed commit must preserve the previous mount batch and its snapshot");
    const auto previous = scene->project(surface);
    check(previous.size() == 1 && previous.front().bounds == Rect{0, 0, 100, 20});

    const auto retry = layout.commit();
    check(count_ops(retry, CreateNode) == 1 && count_ops(retry, SetBounds) == 2 &&
          count_ops(retry, SetName) == 1, "retry must emit the pending tree, bounds and name changes");
    const auto fragments = retry.virtual_accessibility()->project(surface);
    check(fragments.size() == 1 && fragments.front().bounds == Rect{0, 0, 60, 20},
          "retry must publish geometry for the resized surface");
    check(layout.commit().size() == 0, "the next commit must have no pending changes");
}

void test_layout_commit_removes_provider_during_text_measurement() {
    static std::function<void()> on_measure;
    LayoutPipeline layout({100, 80}, 256, [](std::string_view, uint32_t, float, float) {
        if (on_measure) std::exchange(on_measure, {})();
        return ShapedText{20, 10, 1};
    });
    const auto provider = [] {
        return std::vector<VirtualAccessNode>{{.stable_key = "content", .role = Role::Text,
            .bounds_in_surface = {0, 0, 100, 20}}};
    };
    const auto root = layout.create_node(kNoNode, {.virtual_accessibility = provider});
    auto surface_spec = box(100, 20);
    surface_spec.primitive = PrimitiveKind::Canvas;
    surface_spec.virtual_accessibility = provider;
    const auto surface = layout.create_node(root, std::move(surface_spec));
    const auto label = layout.create_node(root, text("Before"));
    const auto original_scene = layout.commit().virtual_accessibility();
    original_scene->set_active(true);
    check(original_scene->contains(surface));

    layout.resize({60, 80});
    layout.set_text(label, "After");
    layout.set_name(root, "Updated");
    on_measure = [&] { layout.set_virtual_accessibility(surface, {}); };
    const auto batch = layout.commit();
    check(!on_measure, "expected text measurement to remove the provider during commit");
    check(count_ops(batch, SetBounds) > 0 && count_ops(batch, SetText) == 1 && count_ops(batch, SetName) == 1);
    const auto scene = batch.virtual_accessibility();
    check(layout.last_batch().bytes().data() == batch.bytes().data() &&
          layout.last_batch().virtual_accessibility() == scene);
    check(!original_scene->contains(surface) && scene->surfaces() == std::vector<NodeId>{root});
    const auto previous = original_scene->project(root);
    const auto current = scene->project(root);
    check(previous.size() == 1 && previous.front().bounds == Rect{0, 0, 100, 20});
    check(current.size() == 1 && current.front().bounds == Rect{0, 0, 60, 20});

    layout.set_virtual_accessibility(surface, provider);
    check(!scene->contains(surface), "the committed frame must exclude the detached surface");
    const auto next = layout.commit();
    check(next.size() == 0 && next.virtual_accessibility()->contains(surface));
}

void test_owned_virtual_accessibility_lifetime() {
    std::shared_ptr<VirtualAccessibilityScene> scene;
    {
        LayoutPipeline layout({120, 80});
        std::binary_semaphore entered{0}, proceed{0};
        const auto surface = layout.create_node(kNoNode, {.primitive = PrimitiveKind::Canvas,
            .virtual_accessibility = [&] {
                check(scene->active() && !scene->empty());
                entered.release();
                check(proceed.try_acquire_for(std::chrono::seconds(5)), "provider did not resume");
                return std::vector<VirtualAccessNode>{{.stable_key = "retired", .role = Role::Text,
                    .label = "Old content", .bounds_in_surface = {0, 0, 10, 10}}};
            }});
        const OwnedMountBatch batch(layout.commit());
        scene = batch.view().virtual_accessibility();
        std::vector<ProjectedAccessNode> fragments;
        std::jthread host([&] {
            scene->set_active(true);
            fragments = scene->project(surface);
        });
        check(entered.try_acquire_for(std::chrono::seconds(5)), "host did not inspect the surface");
        layout.remove_node(surface);
        (void)layout.commit();
        proceed.release();
        host.join();
        check(fragments.empty() && !scene->contains(surface));
    }
    scene->set_active(true);
    check(!scene->active() && scene->empty());
}

void test_agent_virtual_accessibility() {
    AgentLifecycleFixture fixture;
    fixture.attach();
    auto& sim = fixture.sim;
    const auto view = sim.create_node(kNoNode, {.role = Role::Group});
    size_t calls = 0;
    sim.set_virtual_accessibility(view, [&] {
        ++calls;
        return std::vector<VirtualAccessNode>{{.stable_key = "picture", .role = Role::Image,
            .label = "Cover", .bounds_in_surface = {0, 0, 32, 16}}};
    });
    (void)sim.commit();
    (void)sim.agent().snapshot();
    check(calls == 0 && !sim.assistive_tech_active());
    check(sim.agent().accessibility_tree_json().find("\"stable_key\":\"picture\"") != std::string::npos);
    check(calls == 1 && sim.assistive_tech_active());
}

void test_hir_virtual_accessibility() {
    ViewNode surface{.structural_slot_id = 1, .primitive = PrimitiveKind::Canvas};
    surface.props = {
        {PropertyId::Width, DIRTY_LAYOUT, f32(80)},
        {PropertyId::Height, DIRTY_LAYOUT, f32(30)},
        {PropertyId::AccessibilityRole, DIRTY_TREE, {EnumTag32, uint8_t(Role::Heading), {}}},
        {PropertyId::HeadingLevel, DIRTY_TREE, {U32, 3, {}}},
        {PropertyId::RoleDescription, DIRTY_TREE, word("Panel")},
        {PropertyId::VirtualAccessibility, DIRTY_TREE, {Bool, 1, {}}},
    };
    ViewHirUnit hir;
    hir.templates = {{0, {surface}}};
    SimWindow sim({160, 80});
    sim.mount_view_hir(hir, {.accessibility = [](HirLocation at) -> Accessibility {
        check(at.structural_slot_id == 1);
        return {.name = "Result", .virtual_accessibility = [] {
            return std::vector<VirtualAccessNode>{{.stable_key = "result", .role = Role::Paragraph,
                .label = "Pending", .bounds_in_surface = {1, 1, 40, 20}}};
        }};
    }});
    const auto tree = sim.accessibility_tree_json();
    check(tree.find("\"role\":\"Heading\",\"name\":\"Result\",\"heading_level\":3,\"role_description\":\"Panel\"") !=
          std::string::npos);
    check(tree.find("\"stable_key\":\"result\",\"role\":\"Paragraph\"") != std::string::npos);
}

void test_dirty_tiers() {
    LayoutPipeline pipeline({1024, 768});
    const auto root = pipeline.create_node(kNoNode, {});
    auto panel_spec = box(220, 150);
    panel_spec.style.repaint_boundary = true;
    const auto panel = pipeline.create_node(root, panel_spec);
    const auto neighbor = pipeline.create_node(root, panel_spec);
    const auto a = pipeline.create_node(panel, text("A"));
    const auto b = pipeline.create_node(panel, text("B"));
    const auto c = pipeline.create_node(panel, text("C"));
    const auto d = pipeline.create_node(panel, text("D"));
    const auto mounted = pipeline.commit();
    check(count_ops(mounted, CreateNode) == 7);
    check(count_ops(mounted, SetRepaintLayer) == 2);
    check(pipeline.node(panel).boundary_flags == (BOUNDARY_RELAYOUT_RIGID | BOUNDARY_REPAINT_LAYER));

    auto style = pipeline.node(a).style;
    style.composite.opacity = 0.5f;
    pipeline.set_style(a, style);
    auto batch = pipeline.commit();
    check(batch.size() == 1 && count_ops(batch, SetComposite) == 1);
    check(pipeline.trace().composite_ops == 1);
    check(pipeline.trace().relayout_nodes == 0 && pipeline.trace().repaint_layers == 0);

    style.paint.bg = 0xff00ffaa;
    pipeline.set_style(a, style);
    batch = pipeline.commit();
    check(batch.size() == 1 && count_ops(batch, SetPaint) == 1);
    check(batch.op(0).payload.paint.bg == style.paint.bg);
    check(pipeline.trace().relayout_nodes == 0 && pipeline.trace().repaint_layers == 1);
    check(pipeline.trace().composite_ops == 0);

    const auto cached = pipeline.node(a).bounds;
    pipeline.set_text(a, "text still on a single line");
    batch = pipeline.commit();
    check(batch.size() == 1 && count_ops(batch, SetText) == 1);
    check(pipeline.node(a).bounds == cached);
    check(pipeline.trace().relayout_nodes == 5);
    check(pipeline.visited_in_last_layout(panel) && pipeline.visited_in_last_layout(a));
    check(!pipeline.visited_in_last_layout(neighbor) && !pipeline.visited_in_last_layout(root));

    const std::vector<NodeId> order{c, a, d, b};
    pipeline.reorder_children(panel, order);
    batch = pipeline.commit();
    check(count_ops(batch, MoveNode) == 2, "four children with LIS length two require two moves");
    check(children(pipeline, panel) == order);
    check(pipeline.node(c).bounds.y == 0 && pipeline.node(c).hitbox.z_index == 0);
    check(pipeline.node(b).hitbox.z_index == 3);
    check(pipeline.trace().relayout_nodes == 5);
    check(!pipeline.visited_in_last_layout(neighbor) && !pipeline.visited_in_last_layout(root));

    auto root_style = pipeline.node(root).style;
    root_style.width = 900;
    pipeline.set_style(root, root_style);
    batch = pipeline.commit();
    check(count_ops(batch, SetBounds) == 1);
    check(pipeline.node(root).bounds.w == 900);
    check(pipeline.trace().relayout_nodes == 7);
    check(pipeline.visited_in_last_layout(root) && pipeline.visited_in_last_layout(neighbor));

    panel_spec.style.height += 20;
    pipeline.set_style(panel, panel_spec.style);
    (void)pipeline.commit();
    check(pipeline.node(neighbor).bounds.y == 170, "changing a boundary's own size reflows its parent");
    check(pipeline.visited_in_last_layout(root) && pipeline.visited_in_last_layout(neighbor));
}

void test_flex_layout() {
    LayoutPipeline pipeline({300, 90});
    NodeSpec root_spec;
    root_spec.style.direction = Direction::Row;
    root_spec.style.align = Align::Center;
    root_spec.style.padding = Edges::all(10);
    root_spec.style.gap = 10;
    const auto root = pipeline.create_node(kNoNode, root_spec);
    auto fixed = box(40, 20);
    fixed.style.margin = Edges::all(5);
    const auto a = pipeline.create_node(root, fixed);
    auto flex = box(-1, 20);
    flex.style.flex = 1;
    flex.style.min_width = 20;
    flex.style.max_width = 45;
    const auto b = pipeline.create_node(root, flex);
    flex.style.flex = 2;
    flex.style.max_width = -1;
    const auto c = pipeline.create_node(root, flex);
    auto overlay = box(15, 15);
    overlay.primitive = PrimitiveKind::Overlay;
    overlay.style.overlay_x = 100;
    overlay.style.overlay_y = 2;
    const auto layer = pipeline.create_node(root, overlay, a);
    (void)pipeline.commit();

    check(pipeline.node(a).bounds == Rect{15, 35, 40, 20});
    check(pipeline.node(b).bounds == Rect{70, 35, 45, 20});
    check(pipeline.node(c).bounds == Rect{125, 35, 165, 20});
    check(pipeline.node(layer).bounds == Rect{110, 12, 15, 15});
    check(pipeline.node(layer).hitbox.z_index == 3);
    check(pipeline.node(b).boundary_flags & BOUNDARY_RELAYOUT_RIGID);
    check(!pipeline.has_layout_overflow() && !pipeline.has_overlapping_hitboxes());
}

void test_stack_flex_minimums() {
    LayoutPipeline pipeline({300, 40});
    NodeSpec row;
    row.style.direction = Direction::Row;
    const auto root = pipeline.create_node(kNoNode, row);
    auto child = box(-1, 20);
    child.style.min_width = 60;
    child.style.flex = 1;
    const auto a = pipeline.create_node(root, child);
    child.style.min_width = 30;
    child.style.flex = 2;
    const auto b = pipeline.create_node(root, child);
    child.style.flex = 1;
    const auto c = pipeline.create_node(root, child);
    (void)pipeline.commit();
    check(pipeline.node(a).bounds == Rect{0, 0, 105, 20});
    check(pipeline.node(b).bounds == Rect{105, 0, 120, 20});
    check(pipeline.node(c).bounds == Rect{225, 0, 75, 20});

    auto capped = pipeline.node(a).style;
    capped.max_width = 75;
    pipeline.set_style(a, capped);
    (void)pipeline.commit();
    check(pipeline.node(a).bounds == Rect{0, 0, 75, 20});
    check(pipeline.node(b).bounds == Rect{75, 0, 140, 20});
    check(pipeline.node(c).bounds == Rect{215, 0, 85, 20});
}

void test_flex_intrinsic_cross_relayout() {
    constexpr std::string_view wrapped = "abcdefghijklmnopqrst";
    for (const bool nested : {false, true}) {
        LayoutPipeline pipeline({50, 100});
        NodeSpec row;
        row.style.direction = Direction::Row;
        row.style.align = Align::Center;
        const auto root = pipeline.create_node(kNoNode, row);
        (void)pipeline.create_node(root, box(15, 20));
        auto label = text("short");
        label.style.font_size = 10;
        auto flex = nested ? NodeSpec{} : label;
        flex.style.flex = 1;
        flex.boundary_flags = BOUNDARY_RELAYOUT_RIGID; // Legacy ViewHIR flag.
        const auto flex_child = pipeline.create_node(root, flex);
        const auto leaf = nested ? pipeline.create_node(flex_child, label) : flex_child;
        (void)pipeline.commit();
        check(pipeline.node(flex_child).bounds == Rect{15, 44, 35, 12});
        check(!(pipeline.node(flex_child).boundary_flags & BOUNDARY_RELAYOUT_RIGID));

        pipeline.set_text(leaf, wrapped);
        (void)pipeline.commit();
        check(pipeline.node(flex_child).bounds == Rect{15, 32, 35, 36});
        check(pipeline.visited_in_last_layout(root));

        auto style = pipeline.node(leaf).style;
        style.font_size = 5;
        pipeline.set_style(leaf, style);
        (void)pipeline.commit();
        check(pipeline.node(flex_child).bounds == Rect{15, 44, 35, 12});
        check(pipeline.visited_in_last_layout(root));

        row.style.align = Align::Stretch;
        pipeline.set_style(root, row.style);
        (void)pipeline.commit();
        check(pipeline.node(flex_child).bounds == Rect{15, 0, 35, 100});
        check(pipeline.node(flex_child).boundary_flags & BOUNDARY_RELAYOUT_RIGID);
        pipeline.set_text(leaf, "short");
        (void)pipeline.commit();
        check(!pipeline.visited_in_last_layout(root) && pipeline.visited_in_last_layout(flex_child));
    }

    LayoutPipeline pipeline({35, 100});
    const auto root = pipeline.create_node(kNoNode, {});
    NodeSpec row;
    row.style.direction = Direction::Row;
    const auto container = pipeline.create_node(root, row);
    auto label = text("short");
    label.style.flex = 1;
    label.style.font_size = 10;
    const auto leaf = pipeline.create_node(container, label);
    (void)pipeline.commit();
    check(pipeline.node(leaf).bounds.h == 12);
    pipeline.set_text(leaf, wrapped);
    (void)pipeline.commit();
    check(pipeline.node(leaf).bounds.h == 36, "stretch must follow its parent's intrinsic height");
    check(pipeline.visited_in_last_layout(root));
}

void test_align_self_intrinsic_relayout() {
    LayoutPipeline pipeline({35, 100});
    NodeSpec row;
    row.style.direction = Direction::Row;
    const auto root = pipeline.create_node(kNoNode, row);
    auto label = text("short");
    label.boundary_flags = BOUNDARY_RELAYOUT_RIGID;
    label.style.width = 35;
    label.style.font_size = 10;
    const auto leaf = pipeline.create_node(root, label);
    (void)pipeline.commit();
    check(pipeline.node(leaf).bounds == Rect{0, 0, 35, 100});
    check(pipeline.node(leaf).boundary_flags & BOUNDARY_RELAYOUT_RIGID);

    label.style.align_self = Align::Center;
    pipeline.set_style(leaf, label.style);
    (void)pipeline.commit();
    check(pipeline.node(leaf).bounds == Rect{0, 44, 35, 12});
    check(!(pipeline.node(leaf).boundary_flags & BOUNDARY_RELAYOUT_RIGID));

    pipeline.set_text(leaf, "abcdefghijklmnopqrst");
    (void)pipeline.commit();
    check(pipeline.visited_in_last_layout(root));
    check(pipeline.node(leaf).bounds == Rect{0, 32, 35, 36});
}

void test_text_cache() {
    ShapedTextCache cache(2);
    const auto a = cache.measure("alpha", 0, 14, 80.06f);
    (void)cache.measure("beta", 0, 14, 80.06f);
    check(cache.measure("alpha", 0, 14, 80.19f) == a);
    (void)cache.measure("gamma", 0, 14, 80.06f);
    check(cache.measure("alpha", 0, 14, 80.19f) == a);
    (void)cache.measure("beta", 0, 14, 80.06f);
    check(cache.size() == 2 && cache.capacity() == 2);
    check(cache.cache_hits() == 2 && cache.cache_misses() == 4, "beta must be the least recent entry");
    (void)cache.measure("beta", 0, 14, 80.25f);
    (void)cache.measure("beta", 4, 14, 80.25f);
    (void)cache.measure("beta", 4, 16, 80.25f);
    check(cache.size() == 2 && cache.cache_misses() == 7);

    LayoutPipeline pipeline({80.01f, 90});
    const auto root = pipeline.create_node(kNoNode, {});
    (void)pipeline.create_node(root, text("A long string with UTF-8 字 and a newline.\nIt wraps."));
    (void)pipeline.commit();
    const auto& bridge = pipeline.text_measure_bridge();
    check(bridge.cache_misses() == 1, "initial width needs one paragraph measurement");
    const auto hits = bridge.cache_hits();
    for (size_t i = 0; i < 25; ++i) {
        pipeline.resize({i % 2 ? 80.01f : 80.21f, 90});
        (void)pipeline.commit();
    }
    check(bridge.cache_hits() > hits);
    check(bridge.cache_misses() == 2, "each distinct width needs one paragraph measurement");
}

void test_text_run() {
    ShapedTextCache cache(1);
    std::string source;
    for (size_t i = 0; i < 400; ++i) source += "a漢é𐐀b\n";
    const auto content = TextFingerprint::of(source);
    auto small = cache.shape(source, content, 0, 10, 20.01f);
    auto large = cache.shape(source, content, 0, 10, 20.24f);
    check(cache.cache_misses() == 1 && cache.cache_hits() == 1);
    (void)cache.measure("eviction", 0, 10, 20);
    check(small.bounds() == large.bounds() && small.bounds() == ShapedText{20, 9612, 801});

    const auto read = [](ShapedTextRun& run, std::span<ShapedGlyph> buffer) {
        std::vector<ShapedGlyph> output;
        while (!run.done()) {
            const auto count = run.read(buffer);
            output.insert(output.end(), buffer.begin(), buffer.begin() + count);
        }
        return output;
    };
    std::array<ShapedGlyph, 3> small_buffer{};
    std::array<ShapedGlyph, 41> large_buffer{};
    const auto glyphs = read(small, small_buffer);
    check(glyphs == read(large, large_buffer) && glyphs.size() == 2000);
    check(glyphs[1] == ShapedGlyph{0x6f22, 1, 3, 5, 0, 5});
    check(glyphs[3] == ShapedGlyph{0x10400, 6, 4, 15, 0, 5});
    check(glyphs[4] == ShapedGlyph{'b', 10, 1, 0, 12, 5});
    check(glyphs[5] == ShapedGlyph{'a', 12, 1, 0, 24, 5});
    check(glyphs.back().byte_offset + glyphs.back().byte_length == source.size() - 1);
}

void test_sim_events_and_invariants() {
    SimWindow sim({320, 240});
    const auto root = sim.create_node(kNoNode, {});
    NodeId selected = kNoNode;
    for (int i = 1000; i <= 1005; ++i) {
        auto row = box(300, 24);
        row.role = Role::Option;
        row.name = "Order #" + std::to_string(i);
        row.style.repaint_boundary = true;
        selected = sim.create_node(root, std::move(row));
    }
    const auto background = sim.create_signal({U32, 0, {}});
    sim.bind_signal(selected, PropertyId::Bg, background);
    sim.on(selected, EventKind::Click, [&](SimWindow& window, const SimEvent& event) {
        check(event.node_id == selected);
        const auto old = window.layout().node(selected).style.paint.bg;
        window.set_signal(background, {U32, old ^ 0x123456ff, {}});
    });
    (void)sim.commit();
    sim.clear_trace();
    check(!sim.click_by_role(Role::Option, "Order #1006") && sim.last_commit_mount_ops() == 0);
    check(sim.click_by_role(Role::Option, "Order #1005"));
    check(sim.last_commit_mount_ops() == 1 && sim.last_commit_relayout_nodes() == 0);
    check(sim.last_commit_repaint_layers() == 1 && sim.frame_heap_allocs() == 0);
    check(sim.last_batch().op(0).payload.paint.bg == 0x123456ff);
    check(!sim.has_layout_overflow() && !sim.has_overlapping_hitboxes());
    check(sim.accessibility_tree_json().find("\"role\":\"Option\",\"name\":\"Order #1005\"") != std::string::npos);
    check(sim.click_by_role(Role::Option, "Order #1005"));
    check(sim.last_batch().op(0).payload.paint.bg == 0);

    auto overflow = sim.layout().node(selected).style;
    overflow.width = 400;
    sim.set_style(selected, overflow);
    (void)sim.commit();
    check(sim.has_layout_overflow(), "oversized child must report layout overflow");
    overflow.width = 300;
    sim.set_style(selected, overflow);
    auto overlap = box(30, 30);
    overlap.primitive = PrimitiveKind::Overlay;
    const auto overlay = sim.create_node(root, overlap);
    (void)sim.commit();
    check(!sim.has_layout_overflow() && sim.has_overlapping_hitboxes());
    sim.remove_node(overlay);
    (void)sim.commit();
    check(!sim.has_overlapping_hitboxes(), "retiring overlap must clear the invariant");

    auto scroll_spec = box(300, 50);
    scroll_spec.primitive = PrimitiveKind::Scroll;
    const auto scroll = sim.create_node(root, scroll_spec);
    auto input_spec = box(300, 50);
    input_spec.primitive = PrimitiveKind::Input;
    input_spec.role = Role::TextBox;
    const auto first = sim.create_node(scroll, input_spec);
    const auto second = sim.create_node(scroll, input_spec);
    (void)sim.commit();
    check(sim.layout().node(scroll).boundary_flags & BOUNDARY_REPAINT_LAYER);
    check(sim.layout().node(first).hitbox.rect.h == 50 && sim.layout().node(second).hitbox.rect.h == 0);
    bool scrolled = false;
    sim.on(scroll, EventKind::Scroll, [&](SimWindow&, const SimEvent& event) {
        scrolled = event.dx == 0 && event.dy == 50;
    });
    sim.scroll_node(scroll, 0, 50);
    check(scrolled && sim.last_commit_mount_ops() == 1 && sim.last_commit_composite_ops() == 1);
    check(sim.last_commit_relayout_nodes() == 0 && sim.last_commit_repaint_layers() == 0);
    check(sim.layout().node(first).hitbox.rect.h == 0 && sim.layout().node(second).hitbox.rect.h == 50);
    check(!sim.has_layout_overflow() && !sim.has_overlapping_hitboxes());

    std::string received;
    sim.on(second, EventKind::Input, [&](SimWindow&, const SimEvent& event) { received = event.text; });
    sim.input_text(second, "a new value");
    const auto batch = sim.last_batch();
    check(received == "a new value" && batch.size() == 1 && count_ops(batch, SetText) == 1);
    check(batch.string(batch.op(0).payload.text.text) == received);
}

void test_sim_clock() {
    SimClock clock(100);
    std::vector<int> fired;
    (void)clock.schedule(20, [&] {
        check(clock.now_ms() == 120);
        fired.push_back(1);
    });
    (void)clock.schedule(10, [&] {
        check(clock.now_ms() == 110);
        fired.push_back(2);
    });
    (void)clock.schedule(10, [&] {
        check(clock.now_ms() == 110);
        fired.push_back(3);
    });
    (void)clock.schedule(500, [&] {
        check(clock.now_ms() == 600);
        fired.push_back(4);
    });
    check(clock.now_ms() == 100);
    check(clock.settle(100) == 100);
    check(clock.now_ms() == 200 && !clock.is_quiescent());
    check((fired == std::vector<int>{2, 3, 1}));
    check(clock.settle(500) == 400);
    check(clock.now_ms() == 600 && clock.is_quiescent());
    check((fired == std::vector<int>{2, 3, 1, 4}));

    const auto canceled = clock.schedule(10, [&] { check(false, "canceled timer fired"); });
    check(clock.cancel(canceled));
    check(!clock.cancel(canceled));
    check(clock.settle(10) == 0 && clock.now_ms() == 600);

    SimClock film_clock(0);
    std::vector<uint64_t> samples, callbacks;
    (void)film_clock.schedule(30, [&] { callbacks.push_back(film_clock.now_ms()); });
    (void)film_clock.schedule(100, [&] { callbacks.push_back(film_clock.now_ms()); });
    film_clock.film(100, 30, [&](uint64_t elapsed) { samples.push_back(elapsed); });
    check((samples == std::vector<uint64_t>{0, 30, 60, 90, 100}));
    check((callbacks == std::vector<uint64_t>{30, 100}) && film_clock.is_quiescent());

    bool reentrant_rejected = false;
    (void)clock.schedule(0, [&] {
        try {
            (void)clock.settle(1);
        } catch (const std::invalid_argument&) {
            reentrant_rejected = true;
        }
    });
    check(clock.settle(1) == 0 && reentrant_rejected);
}

void test_sim_clock_callback_cap() {
    for (const bool use_advance : {false, true}) {
        SimClock clock;
        size_t fired = 0;
        std::vector<uint64_t> observed;
        for (size_t i = 0; i < 513; ++i) {
            (void)clock.schedule(1, [&] {
                ++fired;
                if (fired == 513) observed.push_back(clock.now_ms());
            });
        }
        if (use_advance) {
            clock.advance(10);
            check(clock.settle(10) == 0);
        } else {
            check(clock.settle(10) == 1);
            (void)clock.settle(0);
        }
        check(fired == 513 && observed == std::vector<uint64_t>{1});
        check(clock.now_ms() == 1);
        check(clock.is_quiescent() && !clock.callback_limit_reached());
    }

    SimClock capped;
    size_t fired = 0;
    for (size_t i = 0; i < 513; ++i) (void)capped.schedule(1, [&] { ++fired; });
    check(capped.settle(10) == 1);
    check(fired == 512 && capped.now_ms() == 1);
    check(capped.callback_limit_reached() && !capped.is_quiescent());
}

void test_sim_agent_generation_scope() {
    SettingsPage page(ApprovalMode::Allow);
    check(page.sim.has_agent());
    Reply lookup(page.sim.query(R"({"text":"Project name"})"));
    check(query_entries(lookup).size() == 1);
    const auto old_ref = query_entries(lookup)[0].at("ref").text();
    check(page.sim.unmount_agent(page.project_handle));
    page.project_handle = page.sim.mount_agent(page.project_mount());

    const auto writes = page.project.writes;
    Reply stale(page.sim.act(R"({"steps":[{"ref":")" + old_ref +
                                R"(","action":"set_value","args":["Stale write"]}]})"));
    check(stale.code() == "stale_ref" && page.project.writes == writes);
    check(page.project.value == word("Kova UI"));

    Reply fresh(page.sim.query(R"({"text":"Project name"})"));
    check(query_entries(fresh).size() == 1 && query_entries(fresh)[0].at("ref").text() != old_ref);
    const auto fresh_ref = query_entries(fresh)[0].at("ref").text();
    Reply write(page.sim.act(R"({"steps":[{"ref":")" + fresh_ref +
                                R"(","action":"set_value","args":["Fresh write"]}]})"));
    check(write.at("ok").flag() && page.project.value == word("Fresh write"));

    page.sim.detach_agent();
    check(!page.sim.has_agent());
    try {
        (void)page.sim.snapshot();
        check(false, "snapshot without AgentBridge was accepted");
    } catch (const std::invalid_argument&) {
    }
}

void test_sim_agent_detach_during_callbacks() {
    {
        AgentLifecycleFixture fixture(true);
        fixture.attach();
        fixture.during_approval = [&] { fixture.sim.detach_agent(); };
        (void)fixture.mount();
        Reply result(fixture.sim.act(R"({"steps":[{"ref":"Lifecycle action","action":"press","args":[]}]})"));
        check(result.at("ok").flag() && fixture.dispatches == 1);
        check(!fixture.sim.has_agent());
    }
    {
        AgentLifecycleFixture fixture;
        fixture.attach();
        fixture.during_dispatch = [&] { fixture.sim.detach_agent(); };
        (void)fixture.mount();
        Reply result(fixture.sim.act(R"({"steps":[{"ref":"Lifecycle action","action":"press","args":[]}]})"));
        check(result.at("ok").flag() && fixture.dispatches == 1);
        check(!fixture.sim.has_agent());
    }
}

void test_sim_agent_generation_across_attachments() {
    AgentLifecycleFixture fixture;
    fixture.attach();
    const auto first = fixture.mount();
    const auto stale_ref = agent_ref(first);

    fixture.sim.detach_agent();
    fixture.attach();
    const auto second = fixture.mount();
    check(second.generation > first.generation);
    check(agent_ref(second) != stale_ref);

    Reply stale(fixture.sim.act(R"({"steps":[{"ref":")" + stale_ref +
                                  R"(","action":"press","args":[]}]})"));
    check(stale.code() == "stale_ref" && fixture.dispatches == 0);

    Reply fresh(fixture.sim.act(R"({"steps":[{"ref":")" + agent_ref(second) +
                                  R"(","action":"press","args":[]}]})"));
    check(fresh.at("ok").flag() && fixture.dispatches == 1);
}

void test_rich_input() {
    using enum PointerKind;
    SimWindow sim({120, 80});
    const auto root = sim.create_node(kNoNode, {.style = {.direction = Direction::Row}});
    const auto scroll = sim.create_node(root, {.primitive = PrimitiveKind::Scroll,
                                              .style = {.width = 60, .height = 30}});
    const auto canvas = sim.create_node(scroll, {.primitive = PrimitiveKind::Canvas,
                                                .style = {.width = 60, .height = 80}});
    const auto other = sim.create_node(root, {.style = {.width = 60}});
    (void)sim.commit();
    check(sim.hit_test(20, 20) == canvas);
    check(sim.hit_test(20, 45) == root);
    check(sim.hit_test(70, 20) == other);
    sim.clock().advance(17);
    std::vector<PointerKind> seen;
    std::vector<PointerKind> other_pointers;
    int key = 0, wheel = 0, menu = 0, other_keys = 0;
    sim.on_input_event(canvas, [&](SimWindow&, NodeId id, const InputEvent& event) {
        check(id == canvas);
        if (const auto* pointer = std::get_if<PointerEvent>(&event)) {
            check(pointer->timestamp_ms == 17);
            seen.push_back(pointer->kind);
            if (pointer->kind == Down)
                check(pointer->button == PointerButton::Primary && pointer->clicks == 2);
        } else if (const auto* press = std::get_if<KeyEvent>(&event)) {
            check(press->timestamp_ms == 17 && press->key == static_cast<Key>('z') &&
                  press->code == PhysicalKey::Y && press->mods == kova::view_backend::Modifier::Control && press->repeat);
            ++key;
            return true;
        }
        return false;
    });
    sim.on_input_event(root, [&](SimWindow&, NodeId, const InputEvent& event) {
        if (const auto* scroll = std::get_if<WheelEvent>(&event)) {
            check(scroll->precise && scroll->phase == WheelPhase::Momentum && scroll->dy == -2);
            ++wheel;
            return true;
        }
        if (const auto* context = std::get_if<ContextMenuEvent>(&event)) {
            check(context->x == 10 && context->y == 20);
            ++menu;
            return true;
        }
        return false;
    });
    sim.on_input_event(other, [&](SimWindow&, NodeId, const InputEvent& event) {
        if (const auto* pointer = std::get_if<PointerEvent>(&event)) other_pointers.push_back(pointer->kind);
        if (std::holds_alternative<KeyEvent>(event)) {
            ++other_keys;
            return true;
        }
        return false;
    });
    sim.pointer_event({Down, 10, 20, PointerButton::Primary, 2});
    check(sim.has_pointer_capture());
    sim.pointer_event({Move, 90, 20});
    sim.pointer_event({Up, 140, 20, PointerButton::Primary});
    check(!sim.has_pointer_capture() && other_pointers.empty());
    check((seen == std::vector{Enter, Down, Move, Up, Leave}));
    check(sim.key_event({Key::Tab}, false, other) && other_keys == 1 && key == 0);
    check(sim.key_event({static_cast<Key>('z'), PhysicalKey::Y, kova::view_backend::Modifier::Control, true}));
    check(sim.wheel_event(10, 20, {0, -2, true, WheelPhase::Momentum}));
    check(sim.context_menu(10, 20) && key == 1 && wheel == 1 && menu == 1);

    sim.pointer_event({Down, 10, 20, PointerButton::Primary, 2});
    sim.pointer_event({Cancel, -20, -20});
    check(!sim.has_pointer_capture() && seen.back() == Cancel);
    sim.pointer_event({Down, 10, 20, PointerButton::Primary, 2});
    (void)sim.frame([&] {
        check(sim.has_pointer_capture() && seen.back() == Down);
        sim.pointer_event({Cancel, -20, -20});
        sim.pointer_event({Cancel, -20, -20});
        check(!sim.has_pointer_capture() && seen.back() == Down);
    });
    check(seen.back() == Cancel && std::count(seen.begin(), seen.end(), Cancel) == 2);
    sim.pointer_event({Down, 10, 20, PointerButton::Primary, 2});
    sim.remove_node(canvas);
    sim.pointer_event({Up, 90, 20, PointerButton::Primary});
    check(!sim.has_pointer_capture());

    SimWindow invalidation({100, 60});
    NodeSpec root_spec;
    root_spec.style.direction = Direction::Row;
    const auto invalidation_root = invalidation.create_node(kNoNode, root_spec);
    const auto left = invalidation.create_node(invalidation_root, {.style = {.width = 50, .height = 60}});
    const auto target = invalidation.create_node(left, {.style = {.width = 50, .height = 60}});
    const auto right = invalidation.create_node(invalidation_root, {.style = {.width = 50, .height = 60}});
    (void)invalidation.commit();
    check(invalidation.hit_test(10, 10) == target);
    invalidation.pointer_event({Down, 10, 10, PointerButton::Primary});
    check(invalidation.has_pointer_capture());
    invalidation.set_subtree_inactive(left, true);
    check(!invalidation.has_pointer_capture());
    invalidation.set_subtree_inactive(left, false);
    (void)invalidation.commit();

    check(invalidation.hit_test(10, 10) == target);
    invalidation.pointer_event({Down, 10, 10, PointerButton::Secondary});
    check(invalidation.has_pointer_capture());
    invalidation.remove_node(left);
    check(!invalidation.has_pointer_capture());
    (void)invalidation.commit();

    const auto remaining = invalidation.layout().node(right).hitbox.rect;
    const auto x = remaining.x + remaining.w / 2;
    const auto y = remaining.y + remaining.h / 2;
    check(invalidation.hit_test(x, y) == right);
    invalidation.pointer_event({Down, x, y, PointerButton::Primary});
    check(invalidation.has_pointer_capture());
    invalidation.pointer_event({Up, x, y, PointerButton::Secondary});
    check(invalidation.has_pointer_capture());
    invalidation.pointer_event({Up, x, y, PointerButton::Primary});
    check(!invalidation.has_pointer_capture());
}

void test_transfer_service() {
    SimWindow sim({80, 40});
    const auto root = sim.create_node(kNoNode, {});
    (void)sim.commit();
    const TransferData data{
        {{{"text/plain", {'h', 'i'}}, {"text/html", {'<', 'b', '>'}},
          {"text/tab-separated-values", {'a', '\t', 'b'}}, {"application/x-keel-grid", {0, 12, 0}}}},
        {{{"image/png", {0x89, 0x50, 0, 0xff}}, {"image/webp", {0, 0xab}}, {"image/jpeg", {0xff, 0xd8}}}},
    };
    auto wire = encode_transfer(data);
    check(wire && decode_transfer(*wire) == data);
    for (size_t length = 0; length < wire->size(); ++length)
        check(!decode_transfer(std::span(*wire).first(length)));
    const auto transfer = sim.transfer();
    const auto written = kova_transfer_write(&transfer, wire->data(), wire->size());
    check(written && kova_transfer_poll(written) == 0);
    kova_transfer_destroy(written);
    const auto ticket = kova_transfer_read(&transfer);
    check(kova_transfer_poll(ticket) == static_cast<int64_t>(wire->size()));
    TransferBytes result(wire->size());
    check(!kova_transfer_copy(ticket, result.data(), result.size() - 1));
    check(kova_transfer_copy(ticket, result.data(), result.size()) && result == *wire);
    kova_transfer_destroy(ticket);
    check(!transfer.write_clipboard({{{{"unsupported/type", {}}}}}));
    transfer.read_clipboard([&](auto read) { check(read == data); });

    TransferRead complete;
    const Transfer async{.read_clipboard = [&](TransferRead read) { complete = std::move(read); }};
    const auto pending = kova_transfer_read(&async);
    check(kova_transfer_poll(pending) == -1);
    kova_transfer_destroy(pending);
    complete(data);

    std::vector<DropPhase> seen;
    sim.on_input_event(root, [&](SimWindow&, NodeId id, const InputEvent& event) {
        check(id == root);
        const auto& drop = std::get<DropEvent>(event);
        seen.push_back(drop.phase);
        if (drop.phase == DropPhase::Hover)
            check(drop.items[0].formats.contains("text/plain") && drop.items[0].formats.at("text/plain").empty());
        if (drop.phase == DropPhase::Drop) check(drop.items == data);
        return true;
    });
    check(sim.drop_event({10, 10, DropPhase::Hover, {{{{"text/plain", {}}}}}}));
    check(sim.drop_event({10, 10, DropPhase::Drop, data}));
    check(sim.drop_event({10, 10, DropPhase::Hover, {{{{"text/plain", {}}}}}}));
    check(!sim.drop_event({100, 10, DropPhase::Leave, {}}));
    check((seen == std::vector{DropPhase::Hover, DropPhase::Drop, DropPhase::Hover, DropPhase::Leave}));
}

void test_cursor_composition() {
    SimWindow sim({80, 40});
    const auto root = sim.create_node(kNoNode, {.style = {.direction = Direction::Row}});
    const auto child = sim.create_node(root, {.style = {.width = 40}});
    const auto signal = sim.create_signal({EnumTag32, static_cast<uint64_t>(CursorStyle::Grab), {}});
    sim.bind_signal(root, PropertyId::Cursor, signal);
    (void)sim.commit();
    check(sim.cursor_at(10, 10) == CursorStyle::Grab);
    check(sim.cursor_at(100, 10) == CursorStyle::Auto);
    check(property_schema(PropertyId::Cursor)->dirty_tier == DIRTY_COMPOSITE);

    sim.pointer_event({PointerKind::Down, 10, 10, PointerButton::Primary});
    sim.set_signal(signal, {EnumTag32, static_cast<uint64_t>(CursorStyle::Grabbing), {}});
    const auto batch = sim.commit();
    check(batch.size() == 0 && sim.last_commit_composite_ops() == 1);
    check(sim.last_commit_relayout_nodes() == 0 && sim.last_commit_repaint_layers() == 0);
    check(sim.cursor_at(100, 10) == CursorStyle::Grabbing);

    sim.pointer_event({PointerKind::Cancel, 100, 10});
    sim.set_cursor(child, CursorStyle::Auto);
    (void)sim.commit();
    check(sim.cursor_at(10, 10) == CursorStyle::Auto && sim.cursor_at(50, 10) == CursorStyle::Grabbing);
    sim.set_cursor(child, CursorStyle::Auto);
    (void)sim.commit();
    check(sim.last_commit_composite_ops() == 0);
}

void test_deferred_pointer_cancel() {
    using enum PointerKind;
    for (bool remove : {false, true}) {
        SimWindow sim({100, 80});
        const auto root = sim.create_node(kNoNode, {});
        const auto parent = sim.create_node(root, {.style = {.width = 100, .height = 80}});
        const auto target = sim.create_node(parent, {.style = {.width = 100, .height = 80}});
        (void)sim.commit();
        check(sim.hit_test(10, 10) == target);

        std::vector<NodeId> canceled;
        sim.on_input_event(parent, [&](SimWindow&, NodeId id, const InputEvent& event) {
            if (const auto* pointer = std::get_if<PointerEvent>(&event); pointer && pointer->kind == Cancel)
                canceled.push_back(id);
            return false;
        });
        sim.on_input_event(target, [&](SimWindow& window, NodeId id, const InputEvent& event) {
            const auto* pointer = std::get_if<PointerEvent>(&event);
            if (!pointer) return false;
            if (pointer->kind == Move) {
                check(window.has_pointer_capture());
                window.pointer_event({Cancel, pointer->x, pointer->y});
                check(!window.has_pointer_capture());
                if (remove) window.remove_node(parent);
                else window.set_subtree_inactive(parent, true);
                check(canceled.empty(), "cancel must wait for the active input handler");
            } else if (pointer->kind == Cancel) {
                check(!window.is_interactive(id) && pointer->x == 110 && pointer->y == 90);
                canceled.push_back(id);
            }
            return false;
        });

        sim.pointer_event({Down, 10, 10, PointerButton::Primary});
        sim.pointer_event({Move, 110, 90});
        sim.pointer_event({Cancel, 110, 90});
        check(canceled == std::vector{target, parent}, "cancel must bubble once through its original route");
        check(!sim.has_pointer_capture());
    }
}

void test_dock_prune_retries_after_blur_route_allocation_failure() {
    SimWindow sim({400, 300});
    DockArea dock(sim, kNoNode, {400, 300});
    const auto group = dock.root_group();
    const auto split = dock.split(group, Direction::Row).value();
    const auto tab = dock.add_tab(group, "Closing");
    const auto remaining = dock.add_tab(split.group, "Remaining");
    const auto panel = dock.tab_panel(tab);
    const auto pane = sim.layout().node(sim.layout().node(panel).parent).parent;
    const auto sash = dock.sash_node(split.sash);
    unsigned blurs = 0;
    sim.on_input_event(pane, [&](SimWindow&, NodeId, const InputEvent& event) {
        if (const auto* focus = std::get_if<FocusEvent>(&event); focus && !focus->focused) {
            ++blurs;
            check(!sim.layout().contains(pane) && !sim.layout().contains(sash));
            check(!dock.group_of(tab) && dock.sash_node(split.sash) == kNoNode);
        }
        return false;
    });
    (void)sim.commit();
    check(sim.focus_input(pane));

    // The committed layout has room for both removals. Fail the blur route snapshot.
    fail_next_allocation = true;
    bool failed = false;
    try {
        (void)dock.close_group(group);
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    check(failed, "expected allocation failure while pruning focused pane");
    check(dock.group_of(tab) == group && dock.active_tab(group) == tab);
    check(dock.sash_node(split.sash) == sash);
    check(sim.layout().contains(pane) && sim.layout().contains(panel) && sim.layout().contains(sash));
    (void)sim.commit();
    check(blurs == 0);

    check(dock.close_group(group));
    check(blurs == 1 && dock.pane_count() == 1 && dock.root_group() == split.group);
    check(dock.tab_count() == 1 && dock.active_tab(split.group) == remaining);
    const auto batch = sim.commit();
    bool removed_pane = false, removed_sash = false;
    for (uint32_t i = 0; i < batch.size(); ++i) {
        const auto op = batch.op(i);
        if (op.opcode != KOVA_MOUNT_REMOVE_NODE) continue;
        removed_pane |= op.node_id == pane;
        removed_sash |= op.node_id == sash;
    }
    check(removed_pane && removed_sash);
}

void test_rich_hir_input() {
    using namespace kova::view_backend;
    ViewHirUnit unit;
    unit.callback_imports.push_back({5, 7, CallbackRole::EventInput});
    ViewNode node;
    node.event_bindings.push_back({static_cast<uint32_t>(BuiltinEventId::Key), 0});
    node.event_bindings.push_back({static_cast<uint32_t>(BuiltinEventId::Focus), 0});
    unit.templates.push_back({0, {node}});
    SimWindow sim({100, 100});
    NodeId target = kNoNode;
    int keys = 0;
    std::vector<bool> focus;
    HirHostBindings host;
    host.dispatch_input = [&](SimWindow&, const CallbackImport& import, NodeId id, const InputEvent& event) {
        check(import.callback_id == 5 && id == target);
        if (const auto* change = std::get_if<FocusEvent>(&event)) {
            check(change->target == target && sim.layout().contains(target) == change->focused);
            focus.push_back(change->focused);
        } else {
            check(std::get<KeyEvent>(event).key == Key::Enter);
            ++keys;
        }
        return true;
    };
    sim.mount_view_hir(unit, std::move(host));
    target = sim.layout().root();
    check(sim.key_event({Key::Enter}) && keys == 1);
    check(sim.focus_input(target));
    sim.remove_node(target);
    check(focus == std::vector<bool>({true, false}));
}

void test_rich_focus_and_text_input() {
    SimWindow sim({100, 80});
    const auto root = sim.create_node(kNoNode, {});
    const auto first = sim.create_node(root, {});
    const auto second = sim.create_node(root, {.primitive = PrimitiveKind::Text});
    (void)sim.commit();
    std::vector<std::pair<NodeId, bool>> focus;
    sim.on_input_event(root, [&](SimWindow&, NodeId id, const InputEvent& event) {
        check(id == root);
        if (const auto* change = std::get_if<FocusEvent>(&event))
            focus.emplace_back(change->target, change->focused);
        return false;
    });
    std::vector<std::u16string> text;
    sim.on_input_event(first, [&](SimWindow& window, NodeId id, const InputEvent& event) {
        if (const auto* key = std::get_if<KeyEvent>(&event); key && key->key == Key::Tab)
            return window.focus_input(second);
        if (const auto* step = std::get_if<TextInputStep>(&event)) {
            check(id == first && step->kind == TextInputStep::Kind::Replace && !step->replacement);
            text.emplace_back(step->text);
            return true;
        }
        return false;
    });

    check(sim.focus_input(first) && sim.focus_input(first));
    check(focus == (std::vector<std::pair<NodeId, bool>>{{first, true}}));
    check(sim.step_text_input({.kind = TextInputStep::Kind::Replace, .text = u"你好"}));
    constexpr auto supplementary = static_cast<Key>(0x1f600);
    check(!sim.key_event({supplementary}, false));
    check(sim.key_event({supplementary}));
    check(text == (std::vector<std::u16string>{u"你好", u"😀"}));
    check(sim.key_event({Key::Tab}));
    sim.on_input_event(second, [](SimWindow& window, NodeId id, const InputEvent& event) {
        if (std::holds_alternative<TextInputStep>(event)) window.set_text(id, "observed");
        return false;
    });
    check(!sim.key_event({static_cast<Key>('a')}));
    check(sim.layout().node(second).text == "observed" && sim.last_batch().size() > 0);
    check(sim.focus_input(kNoNode));
    check(focus == (std::vector<std::pair<NodeId, bool>>{
        {first, true}, {first, false}, {second, true}, {second, false}}));
    check(!sim.step_text_input({.kind = TextInputStep::Kind::Replace, .text = u"unfocused"}));

    focus.clear();
    check(sim.focus_input(first));
    sim.on_input_event(first, [&](SimWindow& window, NodeId, const InputEvent& event) {
        if (!std::holds_alternative<KeyEvent>(event)) return false;
        window.set_subtree_inactive(root, true);
        check(focus.size() == 1 && !window.is_interactive(first));
        return true;
    });
    check(sim.key_event({Key::Escape}));
    check(focus == (std::vector<std::pair<NodeId, bool>>{{first, true}, {first, false}}));
    sim.set_subtree_inactive(root, false);
    check(!sim.step_text_input({.kind = TextInputStep::Kind::Replace, .text = u"still unfocused"}));
    check(focus.size() == 2);
    check(sim.focus_input(first) && focus.size() == 3 && focus.back() == std::pair{first, true});
}

void test_subtree_deactivation_retries_after_blur_route_allocation_failure() {
    SimWindow sim({100, 80});
    const auto root = sim.create_node(kNoNode, {});
    const auto subtree = sim.create_node(root, {});
    const auto target = sim.create_node(subtree, {});
    (void)sim.commit();

    std::vector<bool> focus;
    sim.on_input_event(target, [&](SimWindow&, NodeId, const InputEvent& event) {
        if (const auto* change = std::get_if<FocusEvent>(&event)) focus.push_back(change->focused);
        return std::holds_alternative<KeyEvent>(event);
    });
    check(sim.focus_input(target));

    // Layout storage is already reserved, so the next allocation is for the blur route.
    fail_next_allocation = true;
    bool failed = false;
    try {
        sim.set_subtree_inactive(subtree, true);
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    check(failed, "expected blur route allocation to fail");
    check(sim.is_interactive(target), "failed blur snapshot must leave the subtree active");
    check(sim.key_event({Key::Escape}));
    check(focus == std::vector{true});

    sim.set_subtree_inactive(subtree, true);
    check(!sim.is_interactive(target));
    sim.set_subtree_inactive(subtree, false);
    check(!sim.key_event({Key::Escape}), "reactivation must not restore stale keyboard focus");
    check(sim.focus_input(target));
    check(focus == std::vector{true, false, true});
}

void test_sim_text_input() {
    AgentLifecycleFixture fixture;
    auto& sim = fixture.sim;
    const auto view = sim.create_node(kNoNode, {.primitive = PrimitiveKind::View});
    const auto canvas = sim.create_node(view, {.primitive = PrimitiveKind::Canvas});
    fixture.attach();
    auto rect_binding = fixture.binding();
    rect_binding.preview_rect = [] { return Rect{10, 20, 30, 40}; };
    rect_binding.text_target = canvas;
    const auto with_rect_preview = sim.mount_agent(std::move(rect_binding));
    std::u16string text = u"😀abc";
    const Utf16Range original_selection{2, 5};
    Utf16Range selected = original_selection;
    std::optional<Utf16Range> mark;
    auto range_or_selection = [&](auto range) { return range.value_or(mark.value_or(selected)); };
    const auto client = std::make_shared<TextInputClient>(TextInputClient{
        .replace_text = [&](auto range, auto replacement) {
            const auto target = range_or_selection(range);
            text.replace(target.start, target.end - target.start, replacement);
            const auto caret = target.start + static_cast<uint32_t>(replacement.size());
            selected = {caret, caret};
            mark.reset();
        },
        .set_marked_text = [&](auto range, auto preedit, Utf16Range local) {
            const auto target = range_or_selection(range);
            if (preedit.empty()) {
                text.replace(target.start, target.end - target.start, u"abc");
                selected = original_selection;
                mark.reset();
                return;
            }
            text.replace(target.start, target.end - target.start, preedit);
            mark = Utf16Range{target.start, target.start + static_cast<uint32_t>(preedit.size())};
            selected = {target.start + local.start, target.start + local.end};
        },
        .unmark_text = [&] { mark.reset(); },
        .insert_newline = [&] { text.push_back(u'\n'); },
        .delete_backward = [&] { text.pop_back(); },
        .delete_forward = [&] { text.erase(selected.end); },
        .selection = [&] { return TextSelection{selected.start, selected.end}; },
        .marked_range = [&] { return mark; },
        .text_for_range = [&](Utf16Range range) { return text.substr(range.start, range.end - range.start); },
        .bounds_for_range = [](Utf16Range range) -> std::optional<Rect> {
            return Rect{8.0f * range.start, 30, 8.0f * (range.end - range.start), 16};
        },
        .character_index_at = [](TextPoint point) -> std::optional<uint32_t> {
            return static_cast<uint32_t>(point.x / 8);
        },
        .document_length = [&] { return text.size(); },
    });
    sim.bind_text_input(canvas, client);
    check(sim.focus_text_input(canvas));
    fixture.during_dispatch = [&] { client->replace_text(std::nullopt, u"!"); };
    auto hit = [&] {
        return Reply(sim.act(R"({"steps":[{"ref":"Lifecycle action","action":"press","args":[]}]})"));
    };
    using enum TextInputStep::Kind;
    check(sim.step_text_input({.kind = SetMarked, .text = u"nihao", .selected_in_preedit = {2, 5}}));
    check(mark == Utf16Range{2, 7} && selected == Utf16Range{4, 7});
    check(!sim.step_text_input({.kind = Replace, .replacement = Utf16Range{5, 2}, .text = u"rejected"}));
    check(!sim.step_text_input({.kind = Replace, .replacement = Utf16Range{8, 8}, .text = u"rejected"}));
    check(!sim.step_text_input({.kind = Replace, .replacement = Utf16Range{6, 8}, .text = u"rejected"}));
    check(!sim.step_text_input({.kind = SetMarked, .replacement = Utf16Range{5, 2}, .text = u"rejected"}));
    check(!sim.step_text_input({.kind = SetMarked, .replacement = Utf16Range{6, 8}, .text = u"rejected"}));
    check(!sim.step_text_input({.kind = SetMarked, .text = u"𠮷", .selected_in_preedit = {2, 1}}));
    check(!sim.step_text_input({.kind = SetMarked, .text = u"𠮷", .selected_in_preedit = {1, 3}}));
    check(!sim.step_text_input({.kind = SetMarked, .selected_in_preedit = {1, 1}}));
    check(text == u"😀nihao" && mark == Utf16Range{2, 7} && selected == Utf16Range{4, 7});

    check(sim.step_text_input({.kind = SetMarked, .text = u"你好𠮷", .selected_in_preedit = {1, 4}}));
    check(mark == Utf16Range{2, 6} && selected == Utf16Range{3, 6});
    check(client->text_for_range(*mark) == u"你好𠮷");
    check(client->caret_bounds()->x == 48 && client->character_index_at({48, 30}) == 6);
    check(!hit().at("ok").flag() && !hit().at("ok").flag() && fixture.dispatches == 0);
    check(text == u"😀你好𠮷");
    check(sim.unmount_agent(with_rect_preview));
    auto view_binding = fixture.binding();
    view_binding.preview_node = view;
    (void)sim.mount_agent(std::move(view_binding), canvas);
    check(!hit().at("ok").flag() && fixture.dispatches == 0);

    check(sim.step_text_input({.kind = Escape}));
    check(!sim.step_text_input({.kind = Escape}) && text == u"😀abc" && selected == original_selection);
    check(sim.step_text_input({.kind = SetMarked, .text = u"你好", .selected_in_preedit = {2, 2}}));
    check(sim.step_text_input({.kind = Replace, .replacement = mark, .text = u"您好"}));
    check(text == u"😀您好" && !client->composing());
    check(hit().at("ok").flag() && fixture.dispatches == 1 && text == u"😀您好!");
    unsigned translated = 0;
    bool consume_text = true;
    sim.on_input_event(canvas, [&](SimWindow&, NodeId id, const InputEvent& event) {
        check(id == canvas);
        if (const auto* key = std::get_if<KeyEvent>(&event)) return key->key == Key::Backspace;
        const auto& step = std::get<TextInputStep>(event);
        check(step.kind == Newline);
        ++translated;
        return consume_text;
    });
    check(sim.key_event({Key::Backspace}) && text == u"😀您好!" && translated == 0);
    check(!sim.key_event({Key::Enter}, false) && text == u"😀您好!" && translated == 0);
    check(sim.key_event({Key::Enter}) && text == u"😀您好!" && translated == 1);
    consume_text = false;
    check(sim.key_event({Key::Enter}) && text == u"😀您好!\n" && translated == 2);
    sim.on_input_event(canvas, {});
    check(sim.step_text_input({.kind = DeleteBackward}) && text == u"😀您好!");
    check(sim.step_text_input({.kind = DeleteForward}) && text == u"😀您好!");
    check(sim.step_text_input({.kind = Replace, .replacement = Utf16Range{5, 5}, .text = u"?"}));
    check(text == u"😀您好!?" && selected == Utf16Range{6, 6});

    const auto original_text = text;
    unsigned shrinks = 0;
    sim.on_input_event(canvas, [&](SimWindow&, NodeId, const InputEvent& event) {
        const auto& step = std::get<TextInputStep>(event);
        check(step.replacement == Utf16Range{5, 6});
        text.resize(2);
        selected = {2, 2};
        ++shrinks;
        return false;
    });
    for (const auto kind : {Replace, SetMarked}) {
        text = original_text;
        check(!sim.step_text_input({.kind = kind, .replacement = Utf16Range{5, 6}, .text = u"rejected"}));
        check(text == u"😀" && !mark);
    }
    check(shrinks == 2);
    sim.on_input_event(canvas, {});
    text = original_text;
    selected = {6, 6};

    auto implicit_client = std::make_shared<TextInputClient>(*client);
    implicit_client->document_length = {};
    sim.bind_text_input(canvas, implicit_client);
    check(sim.focus_text_input(canvas));
    check(!sim.step_text_input({.kind = Replace, .replacement = Utf16Range{0, 2}, .text = u"rejected"}));
    check(sim.step_text_input({.kind = Replace, .text = u"!"}) && text == u"😀您好!?!");
    sim.remove_node(view);
    check(!sim.focused_text_input() && !sim.step_text_input({.kind = Unmark}));
}

void test_settings_agent_full_loop() {
    SettingsPage page(ApprovalMode::Allow);
    const auto snapshot_fixture = load_fixture("settings_snapshot.expected.json");
    const auto trajectory_fixture = load_fixture("settings_trajectory.expected.json");
    const auto& approve_case = trajectory_fixture.json.at("cases").items().front();
    const Json* act_request = nullptr;
    const Json* act_receipt = nullptr;
    const Json* undo_expectation = nullptr;
    for (const auto& event : approve_case.at("events").items()) {
        if (!act_request && event.at("op").text() == "act") act_request = &event.at("request");
        if (event.at("expect").text() == "act_result") act_receipt = &event.at("receipt");
        if (event.at("op").text() == "undo_source") undo_expectation = &event.at("expect");
    }
    check(act_request && act_receipt && undo_expectation);
    page.during_approval = [&] {
        page.edit_project_human("Kova UI workspace");
        page.sim.clock().advance(300001);
    };

    Reply snapshot(page.sim.snapshot());
    check_snapshot_fixture(snapshot, snapshot_fixture);
    record_case("settings_page.snapshot", "not_required");
    const auto* project_entry = entry_with_label(snapshot, "Project name");
    const auto* token_entry = entry_with_label(snapshot, "API token");
    const auto* billing_entry = entry_with_label(snapshot, "Billing email");
    const auto* reset_entry = entry_with_label(snapshot, "Reset project");
    check(project_entry && project_entry->at("policy_kind").text() == "Allow");
    check(project_entry->at("value").text() == "Kova UI");
    check(token_entry && token_entry->at("policy_kind").text() == "Secret");
    check(token_entry->at("value").text() == "[redacted]" && token_entry->at("filled").flag());
    check(billing_entry && billing_entry->at("policy_kind").text() == "Redact");
    check(billing_entry->at("value").text() == "[redacted]" && billing_entry->at("is_set").flag());
    check(reset_entry && reset_entry->at("policy_kind").text() == "Deny");
    check(entry_with_label(snapshot, "Recovery codes") == nullptr);

    Reply project_query(page.sim.query(R"({"text":"Project name"})"));
    check(query_entries(project_query).size() == 1);
    const auto project_ref = query_entries(project_query)[0].at("ref").text();
    const auto priya_ref = agent_ref(page.priya_role_handle);
    const auto weekly_ref = agent_ref(page.weekly_handle);

    Reply result(page.sim.act(normalized_json(*act_request)));
    check(result.at("ok").flag() && result.at("turn_id").number<uint64_t>() == 1);
    page.settle_removed_rows();
    const auto& steps = result.at("steps").items();
    const auto& expected_steps = act_receipt->at("steps").items();
    check(steps.size() == expected_steps.size());
    std::map<std::string, std::string> refs;
    for (size_t i = 0; i < steps.size(); ++i) {
        check(steps[i].at("index").number<size_t>() ==
              expected_steps[i].at("index").number<size_t>());
        check(steps[i].at("action").text() == expected_steps[i].at("action").text());
        check(steps[i].at("committed").flag() == expected_steps[i].at("committed").flag());
        refs.emplace(expected_steps[i].at("ref").text(), steps[i].at("ref").text());
    }
    const auto& expected_reveals = act_receipt->at("reveals").items();
    const auto& actual_reveals = result.at("reveals").items();
    check(actual_reveals.size() == expected_reveals.size());
    for (size_t i = 0; i < expected_reveals.size(); ++i)
        check_semantic(actual_reveals[i], expected_reveals[i]);
    if (const auto* expected_values = std::get_if<Json::Object>(&act_receipt->at("values").value)) {
        for (const auto& [expected_ref, expected_value] : *expected_values) {
            const auto mapped = refs.find(expected_ref);
            check(mapped != refs.end());
            check_semantic(result.at("values").at(mapped->second), expected_value);
        }
    }
    check(result.at("values").at(project_ref).text() == "Kova UI workspace");
    check(result.at("values").at(priya_ref).text() == "admin");
    check(result.at("values").at(weekly_ref).flag());
    check(page.approvals == 1 && page.human_confirmed);
    check(page.last_prompt == "Delete this project member?");
    check(page.reveal_approvals == 4);
    check(page.sim.clock().now_ms() == 300001);
    check(page.monotonic == AgentHost::Time{});
    check(page.saved && !page.mateo_present && page.member_count == 23);
    check(page.active_tab == "notifications" && page.weekly_digest.value == flag(true));

    check(page.project.value == word("Kova UI workspace"));
    Reply mateo(page.sim.query(R"({"text":"Mateo Cruz"})"));
    check(query_entries(mateo).empty());
    Reply after_snapshot(page.sim.snapshot());
    check(entry_with_label(after_snapshot, "Recovery codes") == nullptr);
    check(entry_with_label(after_snapshot, "Mateo Cruz") == nullptr);
    const auto* weekly_entry = entry_with_label(after_snapshot, "Weekly digest");
    check(weekly_entry && weekly_entry->at("value").flag());

    Reply history(page.sim.history());
    check(history.items().size() == 5);
    check(history.items()[0].at("label").text() == "Project name");
    check(history.items()[2].at("source").text() == "Keyboard");
    check(history.items()[3].at("label").text() == "Member list");
    check(history.items()[3].at("key").text() == "m24.present");
    for (const auto& transcript : {snapshot.wire, project_query.wire, result.wire, after_snapshot.wire, history.wire}) {
        check(transcript.find("fixture-token-initial") == std::string::npos);
        check(transcript.find("billing@example.invalid") == std::string::npos);
        check(transcript.find("fixture-recovery-code") == std::string::npos);
    }

    const auto old_delete_ref = agent_ref(page.mateo_delete_handle);
    const auto old_delete_generation = page.mateo_delete_handle.generation;
    Reply undone(page.sim.undo_source(UndoSource::Agent));
    check_semantic(undone.at("turn_id"), undo_expectation->at("turn_id"));
    check_semantic(undone.at("reverted_entry_ids"), undo_expectation->at("reverted_entry_ids"));
    check_semantic(undone.at("skipped"), undo_expectation->at("skipped"));
    const auto& restored = undone.at("restored_keyed_items").items();
    check(restored.size() == 1);
    check(restored[0].at("key").text() == "m24" && restored[0].at("action").text() == "restore");
    check(restored[0].at("generation").number<uint64_t>().value_or(0) > old_delete_generation);
    check(page.active_tab == "notifications" && page.project.value == word("Kova UI workspace"));
    check(page.mateo_present && page.member_count == 24 && page.priya_role.value == word("member"));
    check(page.weekly_digest.value == flag(false));
    check(page.mateo_name_handle.generation > old_delete_generation);

    Reply final_history(page.sim.history());
    const auto& expected_history = approve_case.at("history_after_undo").items();
    const auto& final_history_entries = final_history.items();
    check(final_history_entries.size() == expected_history.size());
    for (size_t i = 0; i < expected_history.size(); ++i)
        check_semantic(final_history_entries[i], expected_history[i], {"ref_id"});

    Reply stale(page.sim.act(R"({"steps":[{"ref":")" + old_delete_ref +
                                R"(","action":"press","args":[]}]})"));
    check(stale.code() == "stale_ref" && stale.at("steps").items().empty());
    for (const auto& transcript : {undone.wire, final_history.wire, stale.wire}) {
        check(transcript.find("fixture-token-initial") == std::string::npos);
        check(transcript.find("billing@example.invalid") == std::string::npos);
        check(transcript.find("fixture-recovery-code") == std::string::npos);
    }
    record_case("settings_page.approve_and_undo", "approved");
}

void test_settings_agent_denied_and_expired() {
    {
        SettingsPage page(ApprovalMode::Deny);
        page.sim.clock().advance(300001);
        check(page.monotonic == AgentHost::Time{});
        Reply result(page.sim.act(R"({"steps":[
            {"ref":"General > Project name","action":"set_value","args":["Partial"]},
            {"ref":"Mateo Cruz","action":"press","args":[]}
        ]})"));
        check(result.code() == "approval_denied");
        check(result.at("failed_step").at("index").number<size_t>() == 1);
        const auto& steps = result.at("steps").items();
        check(steps.size() == 1 && steps[0].at("committed").flag());
        check(page.project.value == word("Partial"));
        check(page.mateo_present && !page.mateo_menu.open && page.member_count == 24);
        check(page.approvals == 1 && !page.human_confirmed);
        Reply history(page.sim.history());
        check(history.items().size() == 1);
    }
    {
        SettingsPage page(ApprovalMode::Expire);
        Reply result(page.sim.act(R"({"steps":[
            {"ref":"Mateo Cruz","action":"press","args":[]}
        ]})"));
        check(result.code() == "approval_expired");
        check(result.at("failed_step").at("index").number<size_t>() == 0);
        check(result.at("steps").items().empty());
        check(page.mateo_present && !page.mateo_menu.open && page.member_count == 24);
        check(page.approvals == 1 && page.monotonic > AgentHost::Time{});
        check(page.sim.history() == "[]");
    }
}

void test_settings_reject_after_commit() {
    SettingsPage page(ApprovalMode::Deny);
    Reply result(page.sim.act(R"({"steps":[
        {"ref":"General > Project name","action":"set_value","args":["Agent project"]},
        {"ref":"Mateo Cruz","action":"press","args":[]}
    ]})"));
    check(result.code() == "approval_denied");
    check(result.at("failed_step").at("index").number<size_t>() == 1);
    const auto& steps = result.at("steps").items();
    check(steps.size() == 1 && steps[0].at("committed").flag());
    check(result.at("values").at(steps[0].at("ref").text()).text() == "Agent project");
    check(page.project.value == word("Agent project"));
    check(page.mateo_present && page.member_count == 24);
    check(page.approvals == 1 && !page.human_confirmed);
    Reply history(page.sim.history());
    check(history.items().size() == 1);
    check(history.items()[0].at("label").text() == "Project name");
    record_case("settings_page.reject_after_commit", "denied");
}

void test_settings_invalid_batch() {
    SettingsPage page(ApprovalMode::Allow);
    Reply result(page.sim.act(R"({"steps":[
        {"ref":"General > Project name","action":"set_value","args":["Would otherwise apply"]},
        {"ref":"Priya Shah","action":"set_value","args":["superuser"]}
    ]})"));
    check(result.code() == "invalid_structure");
    check(result.at("failed_step").at("index").number<size_t>() == 1);
    check(result.at("steps").items().empty());
    check(page.project.value == word("Kova UI"));
    check(page.priya_role.value == word("member"));
    check(page.sim.history() == "[]");
    record_case("settings_page.invalid_batch", "not_required");
}

void test_settings_agent_secret_and_policy() {
    SettingsPage page(ApprovalMode::Allow);
    Reply snapshot(page.sim.snapshot());
    check(entry_with_label(snapshot, "Recovery codes") == nullptr);
    Reply hidden(page.sim.query(R"({"text":"Recovery code"})"));
    check(query_entries(hidden).empty());

    Reply reset(page.sim.act(R"({"steps":[
        {"ref":"Reset project","action":"press","args":[]}
    ]})"));
    check(reset.code() == "policy_denied");

    Reply token_guess(page.sim.act(R"({"steps":[
        {"ref":"API token","action":"expect","args":["fixture-token-initial"]}
    ]})"));
    check(token_guess.code() == "policy_denied");

    Reply billing_expect(page.sim.act(R"({"steps":[
        {"ref":"Billing email","action":"expect","args":["is_set"]}
    ]})"));
    check(billing_expect.at("ok").flag());
    check(!billing_expect.at("steps").items()[0].at("committed").flag());

    Reply secret_write(page.sim.act(R"({"steps":[
        {"ref":"API token","action":"set_value","args":["different-guess"]}
    ]})"));
    check(secret_write.at("ok").flag());
    const auto token_ref = secret_write.at("steps").items()[0].at("ref").text();
    check(secret_write.at("values").at(token_ref).text() == "[redacted]");
    Reply secret_clear(page.sim.act(R"({"steps":[
        {"ref":"API token","action":"clear","args":[]}
    ]})"));
    check(secret_clear.at("ok").flag() && page.token.is_set == false);
    check(secret_clear.at("values").at(token_ref).text() == "[redacted]");

    Reply history(page.sim.history());
    check(history.items().size() == 2);
    for (const auto& record : history.items()) {
        check(record.at("redacted").flag());
        check(record.at("previous").text() == "[redacted]" && record.at("value").text() == "[redacted]");
    }
    for (const auto& transcript : {snapshot.wire, hidden.wire, reset.wire, token_guess.wire,
                                   billing_expect.wire, secret_write.wire, secret_clear.wire, history.wire}) {
        check(transcript.find("fixture-token-initial") == std::string::npos);
        check(transcript.find("billing@example.invalid") == std::string::npos);
        check(transcript.find("different-guess") == std::string::npos);
    }
    record_case("settings_page.policy_projection", "not_required");
    record_case("settings_page.secret_blind_write", "not_required");
}

void test_settings_agent_trace_budget() {
    SettingsPage page(ApprovalMode::Allow);
    page.notifications_panel.set_open(true);
    page.email_panel.set_open(true);
    page.delivery.set_open(true);
    page.digest.set_open(true);
    page.sim.clear_trace();
    Reply result(page.sim.act(R"({"steps":[
        {"ref":"Notifications > Delivery > Email > Digest > Weekly digest",
         "action":"set_value","args":[true]}
    ]})"));
    check(result.at("ok").flag() && page.weekly_digest.value == flag(true));
    const auto& trace = page.sim.trace();
    check(trace.mount_ops <= 2 && trace.mount_ops == page.sim.last_batch().size());
    check(trace.relayout_nodes == 0);
    check(trace.repaint_layers == 1 && trace.composite_ops == 0);
    check(trace.heap_allocs == 0);
    check(page.sim.last_commit_mount_ops() == trace.mount_ops);
    check(page.sim.last_commit_relayout_nodes() == 0);
    check(page.reveal_approvals == 0);

    const auto first = page.sim.trace_json();
    const auto second = page.sim.trace_json();
    check(first == second);
    const auto parsed = JsonReader(first).read();
    check(parsed.at("mount_ops").number<size_t>() == trace.mount_ops);
    check(parsed.at("frame_ms").number<double>().value_or(-1) >= 0);
    check(parsed.at("frame_budget_ms").number<double>() == SimWindow::frame_budget_ms);
    check(parsed.at("frame_within_budget").flag() == page.sim.frame_within_budget());
    check(parsed.at("relayout_nodes").number<size_t>() == 0);
    check(parsed.at("repaint_layers").number<size_t>() == trace.repaint_layers);
    check(parsed.at("composite_ops").number<size_t>() == 0);
    check(parsed.at("heap_allocs").number<size_t>() == 0);
    record_case("settings_page.switch_trace", "not_required",
                trace.mount_ops, trace.relayout_nodes);
}

ViewNode hir_node(uint32_t slot, PrimitiveKind kind = PrimitiveKind::View) {
    ViewNode n;
    n.structural_slot_id = slot;
    n.primitive = kind;
    return n;
}

ChildBinding child(uint32_t index) {
    ChildBinding binding;
    binding.index = index;
    return binding;
}

void test_view_hir_and_trace() {
    SimWindow sim({300, 200});
    const auto count = sim.create_signal({U32, 3, {}});
    const auto label = sim.create_signal({I64, 1005, {}});
    std::vector<uint64_t> keys{11, 22, 33};

    ViewHirUnit unit;
    unit.view_id = 42;
    unit.field_imports = {{1, 0, SignalHandle8, 8, 0, 8}, {1, 1, SignalHandle8, 8, 8, 8}};
    unit.callback_imports.push_back({73, 1, CallbackRole::EventVoid, false, "select"});
    auto root = hir_node(10);
    auto each = child(20);
    each.kind = ChildKind::Each;
    each.structural_slot_id = 15;
    each.expression = {{ExprOp::ReadSignal, {}, 0}};
    auto when = child(30);
    when.kind = ChildKind::When;
    when.structural_slot_id = 16;
    when.expression = {constant(Bool, 1)};
    root.children = {each, when};
    auto row = hir_node(21, PrimitiveKind::Text);
    row.boundary_flags = BOUNDARY_REPAINT_LAYER;
    row.props = {{PropertyId::Bg, DIRTY_PAINT, {U32, 1, {}}}};
    row.platform_bags = {{PLATFORM_SIM, {{PropertyId::Bg, DIRTY_PAINT, {U32, 2, {}}}}}};
    row.rx_bindings = {{PropertyId::Text, DIRTY_LAYOUT,
                        {{ExprOp::ReadSignal, {}, 1}, {ExprOp::ToString, {}, 0}}}};
    row.event_bindings = {{331, 0}};
    unit.templates = {{0, {root}}, {20, {row}}, {30, {hir_node(31)}}};

    try {
        sim.mount_view_hir(unit);
        check(false, "unbound HIR dependencies were accepted");
    } catch (const std::invalid_argument&) {
        check(sim.layout().root() == kNoNode);
    }

    HirHostBindings host;
    host.resolve_signal = [&](const FieldImport& field) { return field.field_id == 0 ? count : label; };
    host.item_keys = [&](HirLocation location, uint32_t size) {
        check(location.view_id == 42 && location.structural_slot_id == 15 && size == keys.size());
        return keys;
    };
    host.accessibility = [](HirLocation location) -> Accessibility {
        if (location.item_keys.empty()) return {};
        return {Role::Option, "key " + std::to_string(location.item_keys.back())};
    };
    host.event_ids[0] = 331;
    host.dispatch_event = [](SimWindow& window, const CallbackImport& callback, const SimEvent& event) {
        check(callback.callback_id == 73);
        window.set_property(event.node_id, PropertyId::Bg, {U32, 3, {}});
    };
    sim.mount_view_hir(unit, std::move(host));
    const auto root_id = sim.layout().root();
    const auto ids = children(sim.layout(), root_id);
    check(ids.size() == 4 && sim.layout().node(ids[0]).text == "1005");
    check(sim.layout().node(ids[0]).style.paint.bg == 2);
    check(sim.click_by_role(Role::Option, "key 11") && sim.last_commit_mount_ops() == 1);
    check(sim.layout().node(ids[0]).style.paint.bg == 3);

    keys = {33, 11, 22};
    sim.refresh_hir_children(root_id, 15);
    auto batch = sim.commit();
    check(count_ops(batch, MoveNode) == 1);
    check(children(sim.layout(), root_id) == std::vector<NodeId>{ids[2], ids[0], ids[1], ids[3]});
    check(sim.layout().node(ids[0]).style.paint.bg == 3, "keyed moves preserve retained state");

    keys = {22, 44, 11, 55};
    sim.set_signal(count, {U32, keys.size(), {}});
    batch = sim.commit();
    check(count_ops(batch, MoveNode) == 1);
    check(count_ops(batch, RemoveNode) == 1 && count_ops(batch, CreateNode) == 2);
    const auto updated = children(sim.layout(), root_id);
    check(updated.size() == 5 && updated[0] == ids[1] && updated[2] == ids[0] && updated[4] == ids[3]);
    check(!sim.layout().contains(ids[2]) && sim.layout().node(updated[1]).name == "key 44");

    sim.set_signal(label, {I64, 1006, {}});
    batch = sim.commit();
    check(batch.size() == 4 && count_ops(batch, SetText) == 4, "removed rows must unsubscribe");
    std::ostringstream first, second;
    write_trace(first, sim);
    write_trace(second, sim);
    check(first.str() == second.str() && first.str().find("\"text\":\"1006\"") != std::string::npos);
}

void test_signal_retries_failed_each_plan() {
    SimWindow sim({300, 200});
    const auto count = sim.create_signal({U32, 3, {}});
    std::vector<uint64_t> keys{11, 22, 33};
    std::vector<uint32_t> requested_counts;

    ViewHirUnit unit;
    unit.field_imports = {{1, 0, SignalHandle8, 8, 0, 8}};
    auto root = hir_node(1);
    auto each = child(1);
    each.kind = ChildKind::Each;
    each.structural_slot_id = 3;
    each.expression = {{ExprOp::ReadSignal, {}, 0}};
    auto when = child(2);
    when.kind = ChildKind::When;
    when.structural_slot_id = 4;
    when.expression = {each.expression.front(), constant(U32, 4), {ExprOp::Equal, {}, 0}};
    root.children = {child(1), when, each};
    root.rx_bindings = {{PropertyId::Bg, DIRTY_PAINT, each.expression},
                        {PropertyId::Color, DIRTY_PAINT, each.expression}};
    auto count_label = hir_node(2, PrimitiveKind::Text);
    count_label.rx_bindings = {{PropertyId::Text, DIRTY_LAYOUT,
                                {{ExprOp::ReadSignal, {}, 0}, {ExprOp::ToString, {}, 0}}}};
    unit.templates = {{0, {root, count_label}}, {1, {count_label}}, {2, {hir_node(5)}}};

    HirHostBindings host;
    host.resolve_signal = [count](const FieldImport&) { return count; };
    host.item_keys = [&](HirLocation, uint32_t requested) {
        requested_counts.push_back(requested);
        return keys;
    };
    sim.mount_view_hir(unit, std::move(host));
    const auto root_id = sim.layout().root();
    const auto initial = children(sim.layout(), root_id);
    check(initial.size() == 4);

    try {
        sim.set_signal(count, {U32, 4, {}});
        check(false, "an Each key count mismatch must reject the signal update");
    } catch (const std::invalid_argument& error) {
        check(std::string_view(error.what()) == "HIR Each key count mismatch");
    }
    check(children(sim.layout(), root_id) == initial);
    check(sim.layout().node(root_id).style.paint.bg == 3 && sim.layout().node(root_id).style.paint.color == 3);
    for (const auto id : initial) check(sim.layout().node(id).text == "3");
    check(sim.commit().size() == 0, "failed planning must leave no mount operations");

    keys.push_back(44);
    sim.set_signal(count, {U32, 4, {}});
    const auto batch = sim.commit();
    const auto updated = children(sim.layout(), root_id);
    check(requested_counts == std::vector<uint32_t>{3, 4, 4});
    check(updated.size() == 6 && updated.front() == initial.front());
    check(sim.layout().node(updated[1]).structural_slot_id == 5);
    check(std::equal(initial.begin() + 1, initial.end(), updated.begin() + 2));
    check(count_ops(batch, CreateNode) == 2 && count_ops(batch, SetText) == 5);
    check(sim.layout().node(root_id).style.paint.bg == 4 && sim.layout().node(root_id).style.paint.color == 4);
    check(sim.layout().node(updated.front()).text == "4");
    for (size_t i = 2; i < updated.size(); ++i) check(sim.layout().node(updated[i]).text == "4");

    keys.pop_back();
    sim.set_signal(count, {U32, 3, {}});
    check(count_ops(sim.commit(), RemoveNode) == 2);
    check(children(sim.layout(), root_id) == initial);
    for (const auto id : initial) check(sim.layout().node(id).text == "3");
}

void test_release_gate() {
    using Clock = std::chrono::steady_clock;
    constexpr size_t samples = 1001;
    SimWindow sim({4000, 4000});
    const auto paint = sim.create_signal({U32, 0, {}});
    const auto text_signal = sim.create_signal({I64, 1000, {}});
    ViewHirUnit unit;
    unit.field_imports = {{1, 0, SignalHandle8, 8, 0, 8}, {1, 1, SignalHandle8, 8, 8, 8}};
    unit.style_constants = {
        {{{PropertyId::Height, DIRTY_LAYOUT, f32(160)},
          {PropertyId::Direction, DIRTY_LAYOUT, {EnumTag32, 0, {}}}}},
        {{{PropertyId::Width, DIRTY_LAYOUT, f32(100)},
          {PropertyId::Height, DIRTY_LAYOUT, f32(160)}}},
    };
    auto& nodes = unit.templates.emplace_back().nodes;
    nodes.reserve(10000);
    nodes.push_back(hir_node(1));
    const auto add = [&](uint32_t parent, PrimitiveKind kind) {
        const auto index = static_cast<uint32_t>(nodes.size());
        nodes[parent].children.push_back(child(index));
        nodes.push_back(hir_node(index + 1, kind));
        return index;
    };
    NodeId target = kNoNode;
    for (size_t row = 0; row < 25; ++row) {
        const auto row_index = add(0, PrimitiveKind::View);
        nodes[row_index].style_idx = 0;
        for (size_t col = 0; col < 40; ++col) {
            const auto panel = add(row_index, PrimitiveKind::View);
            nodes[panel].style_idx = 1;
            nodes[panel].boundary_flags = BOUNDARY_RELAYOUT_RIGID | BOUNDARY_REPAINT_LAYER;
            const size_t leaf_count = row * 40 + col < 974 ? 9 : 8;
            for (size_t i = 0; i < leaf_count; ++i) {
                const auto label = add(panel, PrimitiveKind::Text);
                nodes[label].props = {{PropertyId::Text, DIRTY_LAYOUT, {GermanString24, 0, "1000"}}};
                if (row == 12 && col == 20 && i == 4) {
                    target = label + 1;
                    nodes[label].rx_bindings = {
                        {PropertyId::Bg, DIRTY_PAINT, {{ExprOp::ReadSignal, {}, 0}}},
                        {PropertyId::Text, DIRTY_LAYOUT,
                         {{ExprOp::ReadSignal, {}, 1}, {ExprOp::ToString, {}, 0}}},
                    };
                }
            }
        }
    }
    check(nodes.size() == 10000 && target != kNoNode);
    HirHostBindings host;
    host.resolve_signal = [&](const FieldImport& field) { return field.field_id == 0 ? paint : text_signal; };
    sim.mount_view_hir(unit, std::move(host));
    check(sim.last_commit_relayout_nodes() == 10000);
    check(!sim.has_layout_overflow(), "dashboard layout overflow");
    check(!sim.has_overlapping_hitboxes(), "dashboard sibling hitboxes overlap");

    // Populate the paragraph cache for both texts before checking warm-frame allocations.
    for (const uint64_t value : {1001, 1002}) {
        sim.set_signal(text_signal, {I64, value, {}});
        (void)sim.commit();
    }

    const auto run = [&](DirtyTier tier, SignalId signal, MountOpcode opcode) {
        std::array<double, samples> latencies{};
        for (size_t i = 0; i < samples + 64; ++i) {
            sim.set_signal(signal, {tier == DIRTY_LAYOUT ? I64 : U32, 1001 + i % 2, {}});
            observed_allocations = 0;
            count_allocations = true;
            const auto start = Clock::now();
            const auto batch = sim.commit();
            const auto elapsed = Clock::now() - start;
            count_allocations = false;
            check(observed_allocations == 0 && sim.frame_heap_allocs() == 0, "frame allocated on the heap");
            check(batch.size() == 1 && sim.last_commit_mount_ops() == 1);
            check(batch.op(0).node_id == target && count_ops(batch, opcode) == 1);
            check(sim.last_commit_relayout_nodes() == (tier == DIRTY_LAYOUT ? 10 : 0));
            if (i >= 64) latencies[i - 64] = std::chrono::duration<double, std::micro>(elapsed).count();
        }
        const auto median = latencies.begin() + samples / 2;
        std::nth_element(latencies.begin(), median, latencies.end());
        return *median;
    };
    const double paint_us = run(DIRTY_PAINT, paint, SetPaint);
    const double layout_us = run(DIRTY_LAYOUT, text_signal, SetText);
    std::cout << std::fixed << std::setprecision(3)
              << "10,000-node median commit (1,001 samples): paint " << paint_us
              << " us, layout " << layout_us << " us\n";
#ifdef NDEBUG
    check(paint_us <= 150.0 && layout_us <= 150.0, "RFC-0004 release latency gate exceeded");
#endif
}

NodeId reference_hit_test(const LayoutPipeline& layout, NodeId id, float x, float y) {
    if (id == kNoNode || !layout.contains(id)) return kNoNode;
    const auto& node = layout.node(id);
    if (node.inactive || node.style.composite.opacity <= 0.0f) return kNoNode;
    const auto& box = node.hitbox.rect;
    const bool inside = x >= box.x && y >= box.y && x < box.x + box.w && y < box.y + box.h;
    if (!inside && (node.primitive == PrimitiveKind::Scroll || node.primitive == PrimitiveKind::VirtualList))
        return kNoNode;
    NodeId top = kNoNode;
    uint32_t rank = 0;
    for (NodeId child = node.first_child; child != kNoNode; child = layout.node(child).next_sibling) {
        const auto child_rank = layout.node(child).hitbox.z_index;
        if (top != kNoNode && child_rank < rank) continue;
        if (const auto target = reference_hit_test(layout, child, x, y); target != kNoNode) {
            top = target;
            rank = child_rank;
        }
    }
    if (top != kNoNode) return top;
    return inside ? id : kNoNode;
}

void test_spatial_hit_grid_parity_and_throughput() {
    SimWindow sim({1600, 1000});
    NodeSpec root_spec = box(1600, 1000);
    root_spec.style.direction = Direction::Column;
    const NodeId root = sim.create_node(kNoNode, root_spec);

    Style row_style;
    row_style.width = 1600;
    row_style.height = 36;
    row_style.direction = Direction::Row;
    const auto row_arch = StyleArchetype::create(row_style);

    Style panel_style;
    panel_style.width = 40;
    panel_style.height = 36;
    panel_style.direction = Direction::Column;
    const auto panel_arch = StyleArchetype::create(panel_style);

    Style leaf_style;
    leaf_style.width = 38;
    leaf_style.height = 4;
    const auto leaf_arch = StyleArchetype::create(leaf_style);

    std::vector<NodeId> panels;
    for (int r = 0; r < 24; ++r) {
        NodeSpec rspec;
        rspec.style_archetype = row_arch;
        const NodeId row = sim.create_node(root, std::move(rspec));
        for (int c = 0; c < 40; ++c) {
            NodeSpec pspec;
            pspec.style_archetype = panel_arch;
            if ((r + c) % 17 == 0) {
                pspec.style = panel_style;
                pspec.style.order = (c % 3) - 1;
            }
            const NodeId panel = sim.create_node(row, std::move(pspec));
            panels.push_back(panel);
            for (int k = 0; k < 9; ++k) {
                NodeSpec lspec;
                lspec.primitive = PrimitiveKind::Text;
                lspec.text = "cell";
                lspec.style_archetype = leaf_arch;
                (void)sim.create_node(panel, std::move(lspec));
            }
        }
    }

    // Add a clipped Scroll container with scrolled children, an Overlay placed before flow siblings,
    // an inactive subtree, and a zero-opacity subtree.
    NodeSpec scroll_spec = box(320, 80);
    scroll_spec.primitive = PrimitiveKind::Scroll;
    const NodeId scroll = sim.create_node(root, scroll_spec);
    NodeSpec overlay_before_flow = box(90, 40);
    overlay_before_flow.primitive = PrimitiveKind::Overlay;
    overlay_before_flow.style.overlay_x = 12;
    overlay_before_flow.style.overlay_y = 8;
    const NodeId scroll_overlay = sim.create_node(scroll, overlay_before_flow);
    for (int i = 0; i < 8; ++i) {
        (void)sim.create_node(scroll, box(300, 28));
    }
    NodeSpec root_overlay_spec = box(180, 120);
    root_overlay_spec.primitive = PrimitiveKind::Overlay;
    root_overlay_spec.style.overlay_x = 420;
    root_overlay_spec.style.overlay_y = 260;
    const NodeId modal_overlay = sim.create_node(root, root_overlay_spec);

    (void)sim.commit();
    sim.scroll_node(scroll, 0, 35);
    sim.set_subtree_inactive(panels[5], true);
    auto hidden_style = sim.layout().node(panels[9]).style;
    hidden_style.composite.opacity = 0.0f;
    sim.set_style(panels[9], hidden_style);
    (void)sim.commit();

    check(sim.hit_test(450, 300) == modal_overlay, "overlay must win over underlying flow panels");
    check(sim.hit_test(20, 24 * 36 + 10) == scroll_overlay, "overlay inside scroll must win over scrolled flow");

    // Verify 100% parity across 2,000 pseudo-random points (including negative, boundary, and out-of-bounds).
    uint64_t rng = 0x9e3779b97f4a7c15ull;
    const auto next_u32 = [&]() {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return static_cast<uint32_t>((rng * 0x2545f4914f6cdd1dull) >> 32);
    };
    std::vector<std::pair<float, float>> queries;
    queries.reserve(2048);
    for (int i = 0; i < 2048; ++i) {
        const float qx = (static_cast<float>(next_u32() % 18000) / 10.0f) - 100.0f;
        const float qy = (static_cast<float>(next_u32() % 12000) / 10.0f) - 100.0f;
        queries.emplace_back(qx, qy);
        const NodeId expected = reference_hit_test(sim.layout(), root, qx, qy);
        const NodeId actual = sim.hit_test(qx, qy);
        check(actual == expected, "spatial hit grid diverged from reference tree traversal");
    }

    // Paint-only commits must keep warm hit_test at zero heap allocations.
    sim.set_style(panels[0], [&] {
        auto s = sim.layout().node(panels[0]).style;
        s.paint.bg = 0x336699ff;
        return s;
    }());
    (void)sim.commit();
    observed_allocations = 0;
    count_allocations = true;
    NodeId sink = 0;
    for (int i = 0; i < 256; ++i) {
        sink ^= sim.hit_test(queries[static_cast<size_t>(i)].first, queries[static_cast<size_t>(i)].second);
    }
    count_allocations = false;
    check(observed_allocations == 0 && sink != UINT32_MAX, "warm spatial hit_test must not allocate on the heap");

    // Uncommitted deactivation must immediately reflect in hit_test via tree fallback.
    const NodeId before_deactivate = sim.hit_test(450, 300);
    check(before_deactivate == modal_overlay);
    sim.set_subtree_inactive(modal_overlay, true);
    check(sim.hit_test(450, 300) != modal_overlay, "uncommitted set_subtree_inactive must take effect immediately");
    (void)sim.commit();
    check(sim.hit_test(450, 300) == reference_hit_test(sim.layout(), root, 450, 300));

    // Measure Release throughput: spatial grid vs reference tree walk over 4,096 queries.
    for (const auto& [qx, qy] : queries) (void)sim.layout().node(root);
    (void)reference_hit_test(sim.layout(), root, 100, 100);
    const auto tr0 = std::chrono::steady_clock::now();
    uint64_t acc_ref = 0;
    for (int rep = 0; rep < 2; ++rep) {
        for (const auto& [qx, qy] : queries) acc_ref += reference_hit_test(sim.layout(), root, qx, qy);
    }
    const auto tr1 = std::chrono::steady_clock::now();
    (void)sim.hit_test(100, 100);
    const auto t0 = std::chrono::steady_clock::now();
    uint64_t acc_grid = 0;
    for (int rep = 0; rep < 2; ++rep) {
        for (const auto& [qx, qy] : queries) acc_grid += sim.hit_test(qx, qy);
    }
    const auto t1 = std::chrono::steady_clock::now();
    check(acc_grid == acc_ref);
    const double ref_ns = std::chrono::duration<double, std::nano>(tr1 - tr0).count() / (queries.size() * 2.0);
    const double grid_ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / (queries.size() * 2.0);
    std::cout << std::fixed << std::setprecision(2)
              << "10k-node hit_test: tree " << ref_ns << " ns/query -> spatial_grid " << grid_ns << " ns/query\n";
}

void test_hot_cold_split_and_style_archetype_cow() {
    check(LayoutPipeline::hot_node_size() <= 352, "hot node struct must remain compact");

    Style shared_base;
    shared_base.width = 48;
    shared_base.height = 24;
    shared_base.padding = Edges::all(4);
    shared_base.paint.bg = 0x112233ff;
    const auto arch = StyleArchetype::create(shared_base);

    LayoutPipeline layout({400, 300});
    const auto root = layout.create_node(kNoNode, box(400, 300));
    std::vector<NodeId> items;
    for (int i = 0; i < 32; ++i) {
        NodeSpec spec;
        spec.primitive = PrimitiveKind::Text;
        spec.text = "item";
        spec.style_archetype = arch;
        items.push_back(layout.create_node(root, std::move(spec)));
        check(layout.is_style_shared(items.back()), "archetype-backed node should share base style");
    }
    (void)layout.commit();

    // Paint-only and composite-only updates must NOT detach the shared StyleArchetype.
    layout.set_paint(items[0], {.bg = 0x445566ff, .radius = 4});
    check(layout.is_style_shared(items[0]), "set_paint must not COW-detach base style");
    auto comp_only = layout.node(items[1]).style;
    comp_only.composite.opacity = 0.5f;
    layout.set_style(items[1], comp_only);
    check(layout.is_style_shared(items[1]), "composite-only set_style must not COW-detach base style");

    // Layout-affecting set_style detaches only the mutated node.
    auto detached = layout.node(items[2]).style;
    detached.width = 96;
    layout.set_style(items[2], detached);
    check(!layout.is_style_shared(items[2]), "layout mutation must COW-detach target node");
    check(layout.is_style_shared(items[3]), "sibling archetype sharing must remain intact");
    (void)layout.commit();

    // Simultaneous RetainedNode references remain address-stable across sibling lookups.
    const auto& root_ref = layout.node(root);
    const auto& item0_ref = layout.node(items[0]);
    const auto& item2_ref = layout.node(items[2]);
    check(root_ref.first_child == items[0] && item0_ref.style.paint.bg == 0x445566ff &&
          item2_ref.bounds.w == 96, "retained mirror must sync paint and detached layout");

    // Rebinding an archetype reclaims detached owned_style storage.
    layout.set_style_archetype(items[2], arch);
    check(layout.is_style_shared(items[2]), "set_style_archetype must restore COW sharing");
    (void)layout.commit();
    check(layout.node(items[2]).bounds.w == 48, "restored archetype must relayout to shared width");

    // SimWindow HIR style_constants share archetypes even with reactive Paint/Text bindings.
    SimWindow sim({200, 100});
    const auto bg_sig = sim.create_signal({U32, 0x223344ff, {}});
    ViewHirUnit unit;
    unit.field_imports = {{1, 0, SignalHandle8, 8, 0, 8}};
    unit.style_constants = {{{{PropertyId::Width, DIRTY_LAYOUT, f32(60)},
                              {PropertyId::Height, DIRTY_LAYOUT, f32(20)}}}};
    auto& nodes = unit.templates.emplace_back().nodes;
    nodes.push_back(hir_node(1));
    auto leaf = hir_node(2, PrimitiveKind::Text);
    leaf.style_idx = 0;
    leaf.props = {{PropertyId::Text, DIRTY_LAYOUT, {GermanString24, 0, "ok"}}};
    leaf.rx_bindings = {{PropertyId::Bg, DIRTY_PAINT, {{ExprOp::ReadSignal, {}, 0}}}};
    nodes[0].children.push_back(child(1));
    nodes.push_back(std::move(leaf));
    HirHostBindings host;
    host.resolve_signal = [&](const FieldImport&) { return bg_sig; };
    sim.mount_view_hir(unit, std::move(host));
    const NodeId mounted_leaf = sim.layout().node(sim.layout().root()).first_child;
    check(sim.layout().is_style_shared(mounted_leaf), "HIR style_constants with Paint rx must stay shared");
}


void test_lazy_subtree_prepaint() {
    SimWindow sim({900, 640});
    NodeSpec clip_spec = box(900, 640);
    clip_spec.primitive = PrimitiveKind::Scroll;
    const NodeId clip = sim.create_node(kNoNode, clip_spec);

    Style col_style;
    col_style.width = 900;
    col_style.height = 28.0f * 256.0f;
    col_style.direction = Direction::Column;
    NodeSpec col_spec;
    col_spec.style = col_style;
    const NodeId col = sim.create_node(clip, col_spec);

    std::vector<NodeId> rows;
    rows.reserve(256);
    for (int i = 0; i < 256; ++i) {
        NodeSpec rspec = box(900, 28);
        rows.push_back(sim.create_node(col, rspec));
    }
    (void)sim.commit();
    check(sim.hit_test(100, 14) == rows[0]);

    // Multiple consecutive container translations without queries must coalesce prepaint with 0 heap allocs.
    for (int step = 1; step <= 10; ++step) {
        Style moved = col_style;
        moved.composite.ty = -28.0f * static_cast<float>(step);
        sim.set_style(col, moved);
        const auto batch = sim.commit();
        check(batch.size() == 1 && sim.last_commit_relayout_nodes() == 0);
        check(sim.frame_heap_allocs() == 0);
    }
    // Delayed hit_test and node() must materialize exact world hitboxes after 10 coalesced translations (-280 px).
    check(sim.hit_test(100, 14) == rows[10], "lazy prepaint must flush exact hit_test after coalesced translations");
    check(sim.layout().node(rows[10]).hitbox.rect.y == 0.0f, "lazy prepaint must flush exact RetainedNode hitbox");
    check(!sim.has_overlapping_hitboxes() && !sim.has_layout_overflow());

    // Translate outer container, then mutate a nested child before querying hit_test.
    Style moved_again = col_style;
    moved_again.composite.ty = -28.0f * 5.0f;
    sim.set_style(col, moved_again);
    (void)sim.commit();
    auto child_style = box(900, 28).style;
    child_style.composite.tx = 50.0f;
    sim.set_style(rows[5], child_style);
    (void)sim.commit();
    check(sim.hit_test(25, 14) == col, "shifted row[5] left gap should hit parent col");
    check(sim.hit_test(75, 14) == rows[5], "shifted row[5] should hit at translated x");
}

void write_case_results(const std::filesystem::path& path) {
    using kova::conformance::CaseResults;
    const auto suite = kova::conformance::verify_settings_suite(
        std::filesystem::path(KOVA_SOURCE_DIR) / "conformance/fixtures");
    CaseResults results{
        .host = "sim",
        .input_digest = suite.input_digest,
        .view_digest = suite.view_digest,
        .policy_digest = suite.policy_digest,
        .cases = case_results,
    };
    const auto errors = kova::conformance::validate_case_results(results, suite);
    if (!errors.empty()) {
        for (const auto& error : errors) std::cerr << error << '\n';
        check(false, "executed Settings case results are incomplete");
    }
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << kova::conformance::serialize_case_results(results) << '\n';
    output.close();
    check(output.good(), "write executed Settings case results");
}

} // namespace

int main(int argc, char** argv) {
    std::optional<std::filesystem::path> result_path;
    if (argc == 3 && std::string_view(argv[1]) == "--case-results")
        result_path = argv[2];
    else
        check(argc == 1, "usage: kova_ui_sim_pipeline_tests [--case-results <file>]");

    test_mount_abi();
    test_accessibility_metadata();
    test_virtual_accessibility();
    test_owned_virtual_accessibility_clipping();
    test_layout_commit_retries_after_snapshot_allocation_failure();
    test_layout_commit_removes_provider_during_text_measurement();
    test_owned_virtual_accessibility_lifetime();
    test_agent_virtual_accessibility();
    test_hir_virtual_accessibility();
    test_dirty_tiers();
    test_flex_layout();
    test_stack_flex_minimums();
    test_flex_intrinsic_cross_relayout();
    test_align_self_intrinsic_relayout();
    test_text_cache();
    test_text_run();
    test_sim_events_and_invariants();
    test_sim_clock();
    test_sim_clock_callback_cap();
    test_sim_agent_generation_scope();
    test_sim_agent_detach_during_callbacks();
    test_sim_agent_generation_across_attachments();
    test_rich_input();
    test_deferred_pointer_cancel();
    test_dock_prune_retries_after_blur_route_allocation_failure();
    test_rich_hir_input();
    test_cursor_composition();
    test_transfer_service();
    test_rich_focus_and_text_input();
    test_subtree_deactivation_retries_after_blur_route_allocation_failure();
    test_sim_text_input();
    test_settings_agent_full_loop();
    test_settings_agent_denied_and_expired();
    test_settings_reject_after_commit();
    test_settings_invalid_batch();
    test_settings_agent_secret_and_policy();
    test_settings_agent_trace_budget();
    test_view_hir_and_trace();
    test_signal_retries_failed_each_plan();
    test_hot_cold_split_and_style_archetype_cow();
    test_spatial_hit_grid_parity_and_throughput();
    test_lazy_subtree_prepaint();
    test_release_gate();
    if (result_path) write_case_results(*result_path);
}
