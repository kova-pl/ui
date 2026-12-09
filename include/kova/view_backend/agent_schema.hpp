#pragma once

#include "kova/view_backend/kview_verifier.hpp"

#include <array>

namespace kova::view_backend {

inline constexpr std::string_view kAgentSchema = "kova.ui.agent.v1";

struct AgentSchemaNode {
    AgentNodeDescriptor descriptor; // policy_kind is resolved and always present.
    std::optional<AgentPolicy> output_mask;
    std::optional<SourceSpan> source_span;
};

// Whether a resolved descriptor can publish its value as public row text.
[[nodiscard]] bool agent_value_is_public(const AgentSchemaNode& node);

struct AgentSchemaDigests {
    std::array<uint8_t, 32> schema;
    std::array<uint8_t, 32> policy;
    bool operator==(const AgentSchemaDigests&) const = default;
};

struct AgentSidecar {
    std::vector<AgentSchemaNode> nodes;
    AgentSchemaDigests digests;
};

struct KviewAgentArtifact {
    std::vector<uint8_t> view;
    std::string sidecar;
};

[[nodiscard]] KviewAgentArtifact encode_kview_agent_artifact(
    const ViewHirUnit& unit, const KviewEncodeOptions& options = {});

// The host or package loader supplies trusted view bytes and callback contracts.
// Verification checks AGNT and the sidecar before returning a mountable module view.
[[nodiscard]] KviewVerificationResult verify_kview_module(
    std::span<const uint8_t> bytes, const ViewHostRegistry& registry, bool sandbox_mode,
    std::string_view sidecar_json);

// On success, verified_agents receives the complete trusted projection, including
// the non-public slot identities from AGNT that are absent from the sidecar.
[[nodiscard]] KviewVerificationResult verify_kview_module(
    std::span<const uint8_t> bytes, const ViewHostRegistry& registry, bool sandbox_mode,
    std::string_view sidecar_json, AgentSidecar& verified_agents);

// Resolves declared policies through the HIR tree. Returns nodes in numeric
// (template_id, structural_slot_id) order. Invalid input throws std::runtime_error.
[[nodiscard]] std::vector<AgentSchemaNode> project_agent_schema(
    const ViewHirUnit& unit, bool include_source_spans = false);

// Takes the sorted projection from project_agent_schema. Hidden nodes
// participate in the policy digest only.
[[nodiscard]] AgentSchemaDigests compute_agent_schema_digests(
    std::span<const AgentSchemaNode> nodes);
[[nodiscard]] std::array<uint8_t, 32> compute_agent_policy_digest(
    std::span<const AgentSchemaNode> nodes);
[[nodiscard]] std::string serialize_agent_sidecar(
    std::span<const AgentSchemaNode> nodes, std::string_view view_artifact);
[[nodiscard]] std::string generate_view_hir_agent_sidecar(
    std::string_view view_hir_json, bool include_source_spans = false);

// Checks the JSON, view_digest and schema_digest. The policy digest also
// covers Hidden nodes and must be authenticated against the trusted view.
[[nodiscard]] AgentSidecar read_agent_sidecar(
    std::string_view view_artifact, std::string_view sidecar_json);
[[nodiscard]] AgentSidecar verify_view_hir_agent_sidecar(
    std::string_view trusted_view_hir_json, std::string_view sidecar_json);

} // namespace kova::view_backend
