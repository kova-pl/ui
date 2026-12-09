#include "kova/view_backend/agent_schema.hpp"

#include "kova/common/json.hpp"
#include "kova/common/sha256.hpp"

#include <algorithm>
#include <iostream>
#include <source_location>

using namespace kova::view_backend;
using enum AgentPolicy;

namespace {

void check(bool condition, const std::source_location where = std::source_location::current()) {
    if (!condition)
        throw std::runtime_error("check failed on line " + std::to_string(where.line()));
}

void rejects(auto attempt, std::string_view diagnostic,
             const std::source_location where = std::source_location::current()) {
    try {
        attempt();
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).find(diagnostic) != std::string_view::npos, where);
        return;
    }
    check(false, where);
}

ViewHirUnit settings() {
    ViewHirUnit unit;
    unit.target_abi_id = 0x10008;
    unit.callback_imports = {{17, 71, CallbackRole::AgentActionEntry, true, "set_token"},
                             {18, 72, CallbackRole::AgentActionEntry, true, "clear_token"},
                             {19, 73, CallbackRole::AgentActionEntry, true, "save"}};
    auto& root = unit.templates.emplace_back();
    root.template_id = 4;
    root.nodes.resize(5);
    for (uint32_t i = 0; i < root.nodes.size(); ++i)
        root.nodes[i].structural_slot_id = i + 1;
    root.nodes[0].children = {{ChildKind::Node, 1}, {ChildKind::Node, 2}, {ChildKind::Node, 3}};
    root.nodes[3].children = {{ChildKind::Node, 4}};
    root.nodes[1].primitive = PrimitiveKind::Input;
    root.nodes[1].source_span = {"/kova-ws/kova-ui/settings.kova", 4, 3, 4, 29};

    AgentNodeDescriptor container;
    container.template_id = 4;
    container.structural_slot_id = 1;
    container.component_kind = "tabs";
    container.label = "设置";
    container.origin = AgentValueOrigin::Public;
    container.policy_kind = Confirm;
    container.confirmation_prompt = "Update settings?";
    container.agent_flags = FLAG_REVEALS_CHILDREN | FLAG_CLOSED_DOMAIN;
    container.value_domain.kind = AgentDomainKind::ClosedItems;
    container.value_domain.items = {{std::string("general"), "General"}, {int64_t{2}, "Delivery"}};

    AgentNodeDescriptor token;
    token.template_id = 4;
    token.structural_slot_id = 2;
    token.component_kind = "input";
    token.label = "API token";
    token.origin = AgentValueOrigin::Sensitive;
    token.section_chain = {"General"};
    token.value_domain.kind = AgentDomainKind::Text;
    token.policy_kind = Confirm;
    token.confirmation_prompt = "Replace the token?";
    token.actions = {{"set_value", 0, {CodecId::GermanString24}}, {"clear", 1, {}}, {"press", 2, {}}};

    AgentNodeDescriptor save;
    save.template_id = 4;
    save.structural_slot_id = 3;
    save.component_kind = "button";
    save.label = "Save\nchanges";
    save.section_chain = {"General"};
    save.origin = AgentValueOrigin::ProvenDerived;
    save.actions = {{"press", 2, {}}};

    auto hidden = container;
    hidden.structural_slot_id = 4;
    hidden.component_kind = "section";
    hidden.label = "Recovery";
    hidden.policy_kind = Hidden;
    hidden.confirmation_prompt.clear();
    hidden.agent_flags = 0;
    hidden.value_domain = {};

    auto child = save;
    child.structural_slot_id = 5;
    child.label = "Recovery code";
    child.policy_kind = Allow;
    unit.agent_descriptors = {child, token, save, hidden, container};
    return unit;
}

void generates_settings_sidecar() {
    const auto unit = settings();
    const auto hir = serialize_view_hir_json(unit);
    check(parse_view_hir_json(hir) == unit);
    const auto sidecar_json = generate_view_hir_agent_sidecar(hir, true);
    const auto json = kova::common::JsonReader(sidecar_json).read();
    check(json.at("schema").text() == kAgentSchema);
    check(json.at("view_digest").text() == kova::common::sha256_hex(hir));
    check(json.at("schema_digest").text().size() == 64 && json.at("policy_digest").text().size() == 64);

    const auto& nodes = json.at("nodes").items();
    check(nodes.size() == 3);
    check(nodes[0].at("ref_id").text() == "d:4:1");
    check(nodes[0].at("label").text() == "设置");
    check(nodes[0].at("value_domain").at("items").items().size() == 2);
    check(nodes[1].at("policy_kind").text() == "Secret");
    check(nodes[1].at("confirmation_prompt").text() == "Update settings?; Replace the token?");
    check(nodes[1].at("actions").items().size() == 2);
    check(nodes[1].at("source_span").at("file").text() == "/kova-ws/kova-ui/settings.kova");
    check(nodes[2].at("policy_kind").text() == "Confirm");
    check(nodes[2].at("label").text() == "Save\nchanges");
    check(sidecar_json.find("Recovery") == sidecar_json.npos);

    auto reordered = unit;
    std::ranges::reverse(reordered.agent_descriptors);
    const auto reordered_json = generate_view_hir_agent_sidecar(serialize_view_hir_json(reordered));
    const auto reordered_sidecar = kova::common::JsonReader(reordered_json).read();
    check(reordered_sidecar.at("schema_digest").text() == json.at("schema_digest").text());
    check(reordered_sidecar.at("policy_digest").text() == json.at("policy_digest").text());
    check(verify_view_hir_agent_sidecar(hir, sidecar_json).nodes.size() == 3);
    rejects([&] { (void)verify_view_hir_agent_sidecar(hir + "\n", sidecar_json); }, "view_digest");
}

void rejects_explicit_sensitive_allow() {
    auto unit = settings();
    auto& token = unit.agent_descriptors[1];
    token.policy_kind = Allow;
    token.confirmation_prompt.clear();
    rejects([&] { (void)project_agent_schema(unit); }, "E_UI_SENSITIVE_EXPOSED");
}

void hides_unknown_origin() {
    auto unit = settings();
    auto& save = unit.agent_descriptors[2];
    save.origin = AgentValueOrigin::Unknown;
    save.policy_kind = Allow;
    const auto projected = project_agent_schema(unit);
    check(projected[2].descriptor.policy_kind == Hidden);
    check(projected[2].descriptor.actions.empty());
    const auto hir = serialize_view_hir_json(unit);
    const auto sidecar = generate_view_hir_agent_sidecar(hir);
    const auto json = kova::common::JsonReader(sidecar).read();
    check(json.at("nodes").items().size() == 2 && sidecar.find("d:4:3") == sidecar.npos);
}

void authenticates_numeric_domains() {
    auto unit = settings();
    unit.agent_descriptors[2].value_domain = {AgentDomainKind::Number, -0.5, 1, 0.25, {}};
    const auto hir = serialize_view_hir_json(unit);
    const auto json = generate_view_hir_agent_sidecar(hir);
    check(verify_view_hir_agent_sidecar(hir, json).nodes.size() == 3);
    const auto max = json.find("\"max\":1");
    check(max != json.npos);
    auto alternate_spelling = json;
    alternate_spelling.replace(max + 6, 1, "1.0e+00");
    check(verify_view_hir_agent_sidecar(hir, alternate_spelling).nodes.size() == 3);
    auto different_number = json;
    different_number.replace(max + 6, 1, "1.00000000000000000001");
    rejects([&] { (void)verify_view_hir_agent_sidecar(hir, different_number); }, "loses precision");
}

void inherits_policy_across_templates() {
    auto unit = settings();
    auto& container = unit.agent_descriptors.back();
    container.policy_kind = Deny;
    container.confirmation_prompt.clear();
    auto& root = unit.templates.front();
    root.nodes[0].children.push_back({ChildKind::When, 9, kNoIndex, 6,
                                      {{ExprOp::Literal, {CodecId::Bool, 1, {}}}}});
    unit.templates.push_back({9, {{.structural_slot_id = 7}}});
    AgentNodeDescriptor node;
    node.template_id = 9;
    node.structural_slot_id = 7;
    node.component_kind = "input";
    node.label = "Email";
    node.origin = AgentValueOrigin::Public;
    node.policy_kind = Redact;
    unit.agent_descriptors.push_back(node);
    const auto projected = project_agent_schema(unit);
    check(projected[1].descriptor.policy_kind == Deny);
    check(projected[1].output_mask == Secret && projected[1].descriptor.actions.empty());
    check(projected.back().descriptor.policy_kind == Deny);
    check(projected.back().output_mask == Redact);
}

ViewHostRegistry settings_registry(const ViewHirUnit& unit) {
    ViewHostRegistry registry;
    registry.target_abi_id = unit.target_abi_id;
    for (const auto& cb : unit.callback_imports)
        registry.callback_imports.push_back({cb, {}, std::nullopt});
    registry.callback_imports.front().parameters = {CodecId::GermanString24};
    return registry;
}

std::string_view artifact_bytes(std::span<const uint8_t> bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

void rejects_before_mount(const KviewVerificationResult& result, std::string_view diagnostic,
                          const std::source_location where = std::source_location::current()) {
    check(!result.module && result.diagnostic.find(diagnostic) != std::string::npos, where);
}

void binds_kview_to_its_sidecar() {
    const auto unit = settings();
    const auto registry = settings_registry(unit);
    const auto artifact = encode_kview_agent_artifact(unit, {.include_source_map = true});
    const auto verified = verify_kview_module(artifact.view, registry, false, artifact.sidecar);
    check(verified.module.has_value());
    check(verified.module->header().wire_minor == 1);
    const auto agents = verified.module->section(SectionTag::AGNT);
    check(agents && agents->count == unit.agent_descriptors.size());
    KviewCursor cursor(agents->bytes);
    const auto first = read_kview_agent(cursor);
    check(first.template_id == 4 && first.structural_slot_id == 1 &&
          first.policy_and_flags == (3 << 8 | 1) && first.action_count == 0);
    check(cursor.remaining() == agents->length - 32);
    rejects_before_mount(verify_kview_module(artifact.view, registry, false), "requires an agent sidecar");

    for (const auto digest : {"view_digest", "schema_digest", "policy_digest"}) {
        auto tampered = artifact.sidecar;
        const auto offset = tampered.find(std::string("\"") + digest + "\":\"");
        check(offset != std::string::npos);
        auto& hex = tampered[offset + std::string_view(digest).size() + 4];
        hex = hex == '0' ? '1' : '0';
        rejects_before_mount(verify_kview_module(artifact.view, registry, false, tampered), digest);
    }

    const auto bytes = artifact_bytes(artifact.view);
    auto nodes = project_agent_schema(unit);
    nodes[0].descriptor.label = "Forged label";
    auto forged = serialize_agent_sidecar(nodes, bytes);
    rejects_before_mount(verify_kview_module(artifact.view, registry, false, forged),
                         "schema_digest differs from trusted KVW1");
    const auto hir = serialize_view_hir_json(unit);
    rejects([&] { (void)verify_view_hir_agent_sidecar(hir, serialize_agent_sidecar(nodes, hir)); },
            "schema_digest differs from trusted ViewHIR");

    auto changed = artifact.view;
    changed[agents->offset + agents->count * 32 + 32] ^= 1; // Stored policy digest.
    forged = serialize_agent_sidecar(project_agent_schema(unit), artifact_bytes(changed));
    rejects_before_mount(verify_kview_module(changed, registry, false, forged),
                         "policy_digest differs from trusted KVW1");

    auto legacy = unit;
    legacy.agent_descriptors.clear();
    const auto legacy_view = encode_kview_module(legacy);
    const auto legacy_verified = verify_kview_module(legacy_view, registry, false);
    check(legacy_verified.module && legacy_verified.module->header().wire_minor == 0);
    forged = serialize_agent_sidecar(project_agent_schema(unit), artifact_bytes(legacy_view));
    rejects_before_mount(verify_kview_module(legacy_view, registry, false, forged),
                         "requires an AGNT section");
}

void rejects_invalid_agent_records() {
    const auto unit = settings();
    const auto registry = settings_registry(unit);
    const auto artifact = encode_kview_agent_artifact(
        unit, {.required_features = FEAT_AGENT_SCHEMA | FEAT_SANDBOX_PKG});
    check(verify_kview_module(artifact.view, registry, true, artifact.sidecar).module.has_value());
    const auto agents = *KviewModuleView::read(artifact.view).section(SectionTag::AGNT);
    KviewCursor table(agents.bytes);
    (void)read_kview_agent(table);
    const auto second = read_kview_agent(table);
    const auto nodes = project_agent_schema(unit);

    auto reject_bad_index = [&](size_t offset, std::string_view diagnostic) {
        auto bad = artifact.view;
        std::fill_n(bad.begin() + agents.offset + offset, 4, uint8_t{0xfe});
        // Recompute the outer digest so the AGNT decoder must reject the index.
        const auto rebound = serialize_agent_sidecar(nodes, artifact_bytes(bad));
        rejects_before_mount(verify_kview_module(bad, registry, true, rebound), diagnostic);
    };
    reject_bad_index(0, "template or node slot");
    reject_bad_index(4, "template or node slot");
    reject_bad_index(8, "STRP index");
    reject_bad_index(12, "STRP index");
    reject_bad_index(16, "section list offset");
    reject_bad_index(20, "row text slot");
    reject_bad_index(28, "action table offset");
    reject_bad_index(second.section_list_idx + 4, "STRP index");
    reject_bad_index(second.action_table_offset, "STRP index");
    reject_bad_index(second.action_table_offset + 4, "CIMP index");
    reject_bad_index(second.action_table_offset + 12, "argument codec");

    auto bad_host = registry;
    bad_host.callback_imports[0].parameters = {CodecId::Bool};
    rejects_before_mount(verify_kview_module(artifact.view, bad_host, true, artifact.sidecar),
                         "callback signature mismatch");
    bad_host = registry;
    bad_host.callback_imports[0].import.package_callable = false;
    rejects_before_mount(verify_kview_module(artifact.view, bad_host, true, artifact.sidecar),
                         "private to the host");
}

void authenticates_hidden_records_without_publishing_them() {
    auto unit = settings();
    const auto registry = settings_registry(unit);
    const auto artifact = encode_kview_agent_artifact(unit);
    const auto module = KviewModuleView::read(artifact.view);
    const auto agents = *module.section(SectionTag::AGNT);
    KviewCursor records(agents.bytes.subspan(3 * kKviewAgentRecordSize));
    const auto hidden = read_kview_agent(records);
    check(hidden.structural_slot_id == 4 && hidden.policy_and_flags == static_cast<uint8_t>(Hidden));
    check(hidden.kind_str_idx == kNoIndex && hidden.label_prog_or_str == kNoIndex && hidden.action_count == 0);
    check(artifact_bytes(artifact.view).find("Recovery") == std::string_view::npos);

    auto nodes = project_agent_schema(unit);
    const auto digests = compute_agent_schema_digests(nodes);
    nodes.resize(3);
    const auto without_hidden = compute_agent_schema_digests(nodes);
    check(digests.schema == without_hidden.schema && digests.policy != without_hidden.policy);
    const auto forged = serialize_agent_sidecar(nodes, artifact_bytes(artifact.view));
    rejects_before_mount(verify_kview_module(artifact.view, registry, false, forged), "policy_digest");

    auto changed = artifact.view;
    changed[agents.offset + 3 * kKviewAgentRecordSize + 25] ^= FLAG_REVEALS_CHILDREN;
    const auto rebound = serialize_agent_sidecar(project_agent_schema(unit), artifact_bytes(changed));
    rejects_before_mount(verify_kview_module(changed, registry, false, rebound),
                         "policy_digest differs from KVW1 AGNT records");

    auto& parent = unit.agent_descriptors.back();
    parent.policy_kind = Hidden;
    parent.confirmation_prompt.clear();
    const auto all_hidden = encode_kview_agent_artifact(unit);
    check(read_agent_sidecar(artifact_bytes(all_hidden.view), all_hidden.sidecar).nodes.empty());
    check(verify_kview_module(all_hidden.view, registry, false, all_hidden.sidecar).module.has_value());
}

ViewHirUnit repeated_settings(PrimitiveKind collection = PrimitiveKind::View) {
    ViewHirUnit unit;
    unit.target_abi_id = target_abi_id(8);
    unit.templates = {
        {1, {{.structural_slot_id = 1, .primitive = collection, .children = {
            {ChildKind::Each, 2, kNoIndex, 2, {{ExprOp::Literal, {CodecId::U32, 1, {}}}}}
        }}}},
        {2, {{.structural_slot_id = 1, .primitive = PrimitiveKind::Text},
             {.structural_slot_id = 2, .primitive = PrimitiveKind::Input},
             {.structural_slot_id = 3, .primitive = PrimitiveKind::Text}}},
        {3, {{.structural_slot_id = 4, .primitive = PrimitiveKind::Text}}},
    };
    unit.agent_descriptors = {
        {.template_id = 2, .structural_slot_id = 1, .component_kind = "text", .label = "Member name",
         .origin = AgentValueOrigin::ProvenDerived},
        {.template_id = 2, .structural_slot_id = 2, .component_kind = "input", .label = "Member role",
         .row_text_slot = 1, .origin = AgentValueOrigin::Public},
    };
    return unit;
}

void requires_public_text_inside_repeated_rows() {
    for (auto collection : {PrimitiveKind::View, PrimitiveKind::VirtualList}) {
        const auto unit = repeated_settings(collection);
        const auto artifact = encode_kview_agent_artifact(unit);
        const ViewHostRegistry registry{.target_abi_id = unit.target_abi_id};
        check(verify_kview_module(artifact.view, registry, false, artifact.sidecar).module.has_value());
        const auto sidecar = read_agent_sidecar(artifact_bytes(artifact.view), artifact.sidecar);
        check(sidecar.nodes.back().descriptor.row_text_slot == 1);
    }

    auto invalid = repeated_settings();
    const ChildBinding when{ChildKind::When, 2, kNoIndex, 3, {{ExprOp::Literal, {CodecId::Bool, 1, {}}}}};
    auto& children = invalid.templates.front().nodes.front().children;
    children.push_back(when);
    rejects([&] { (void)project_agent_schema(invalid); }, "outside an Each row template");
    children = {when};
    rejects([&] { (void)project_agent_schema(invalid); }, "outside an Each row template");

    invalid = repeated_settings();
    for (auto origin : {AgentValueOrigin::Unknown, AgentValueOrigin::Sensitive}) {
        invalid.agent_descriptors.front().origin = origin;
        rejects([&] { (void)project_agent_schema(invalid); }, "non-public agent row text slot");
    }
    invalid.agent_descriptors.front().origin = AgentValueOrigin::Public;
    for (auto mask : {Redact, Secret, Hidden}) {
        invalid.agent_descriptors.front().policy_kind = mask;
        rejects([&] { (void)project_agent_schema(invalid); }, "non-public agent row text slot");
    }
    invalid = repeated_settings();
    for (const auto slot : {3u, 4u}) {
        invalid.agent_descriptors.back().row_text_slot = slot;
        rejects([&] { (void)project_agent_schema(invalid); }, "non-public agent row text slot");
    }
}

void patch_u32(std::vector<uint8_t>& bytes, size_t offset, uint32_t value) {
    for (size_t i = 0; i < sizeof(value); ++i)
        bytes.at(offset + i) = static_cast<uint8_t>(value >> (8 * i));
}

void verifies_row_text_against_programs_and_agent_policies() {
    const auto unit = repeated_settings(PrimitiveKind::VirtualList);
    const auto artifact = encode_kview_agent_artifact(unit);
    const ViewHostRegistry registry{.target_abi_id = unit.target_abi_id};
    const auto module = KviewModuleView::read(artifact.view);
    const auto programs = *module.section(SectionTag::PROG);
    const auto root = read_kview_program(programs, 0);
    KviewCursor code(root.bytes);
    check(code.read<uint8_t>() == static_cast<uint8_t>(Opcode::OpenNode));
    (void)code.take(11);
    check(code.read<uint8_t>() == static_cast<uint8_t>(Opcode::PushLiteral));
    (void)code.take(12);
    check(code.read<uint8_t>() == static_cast<uint8_t>(Opcode::Each));
    (void)code.take(5);
    const auto each_target = programs.offset + root.offset + root.bytes.size() - code.remaining();

    const auto agents = *module.section(SectionTag::AGNT);
    auto nodes = project_agent_schema(unit);
    auto bad = artifact.view;
    patch_u32(bad, each_target, 3);
    auto rebound = serialize_agent_sidecar(nodes, artifact_bytes(bad));
    rejects_before_mount(verify_kview_module(bad, registry, false, rebound), "outside an Each row template");

    auto verify_policies = [&] {
        const auto digests = compute_agent_schema_digests(nodes);
        const auto digest_offset = agents.offset + agents.count * kKviewAgentRecordSize;
        const auto policy_offset = std::ranges::copy(digests.schema, bad.begin() + digest_offset).out;
        std::ranges::copy(digests.policy, policy_offset);
        const auto forged = serialize_agent_sidecar(nodes, artifact_bytes(bad));
        return verify_kview_module(bad, registry, false, forged);
    };

    // Point at another Text slot in the same row and make the sidecar match.
    bad = artifact.view;
    nodes.back().descriptor.row_text_slot = 3;
    patch_u32(bad, agents.offset + kKviewAgentRecordSize + 20, 3);
    rejects_before_mount(verify_policies(), "row text slot lacks a public descriptor");

    bad = artifact.view;
    nodes.back().descriptor.row_text_slot = 1;
    nodes.front().descriptor.policy_kind = Secret;
    bad[agents.offset + 24] = static_cast<uint8_t>(Secret);
    rejects_before_mount(verify_policies(), "row text slot lacks a public descriptor");
}

} // namespace

int main() {
    try {
        generates_settings_sidecar();
        rejects_explicit_sensitive_allow();
        hides_unknown_origin();
        authenticates_numeric_domains();
        inherits_policy_across_templates();
        binds_kview_to_its_sidecar();
        rejects_invalid_agent_records();
        authenticates_hidden_records_without_publishing_them();
        requires_public_text_inside_repeated_rows();
        verifies_row_text_against_programs_and_agent_policies();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
