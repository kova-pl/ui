#pragma once

#include "settings_suite.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kova::conformance {

struct EvidenceRecord {
    std::string input_digest;
    std::string build_digest;
    std::string policy_digest;
    std::string host;
    std::string case_id;
    std::string status;
    std::string approval;
    uint64_t mount_ops = 0;
    uint64_t relayout_nodes = 0;
};

struct CaseResult {
    std::string case_id;
    std::string status;
    std::string approval;
    uint64_t mount_ops = 0;
    uint64_t relayout_nodes = 0;
};

struct CaseResults {
    std::string host;
    std::string input_digest;
    std::string view_digest;
    std::string policy_digest;
    std::vector<CaseResult> cases;
};

struct EvidenceValidation {
    std::vector<std::string> errors;
    size_t records = 0;

    [[nodiscard]] bool ok() const noexcept { return errors.empty(); }
};

// build_digest covers the suite's view/expectation inputs, the host identity,
// and the exact host executable bytes. records are current only when all three
// are re-supplied.
[[nodiscard]] std::string compute_evidence_build_digest(
    std::string_view host, std::span<const uint8_t> host_build,
    const SettingsConformance& suite);

[[nodiscard]] EvidenceRecord make_evidence_record(
    std::string host, std::string case_id, std::string status, std::string approval,
    std::string build_digest, const SettingsConformance& suite,
    uint64_t mount_ops = 0, uint64_t relayout_nodes = 0);

[[nodiscard]] std::string serialize_evidence_record(const EvidenceRecord& record);
[[nodiscard]] std::string serialize_evidence_jsonl(
    std::span<const EvidenceRecord> records);

// Parses the JSONL store strictly. Throws std::runtime_error with the line
// number for malformed records.
[[nodiscard]] std::vector<EvidenceRecord> read_evidence_jsonl(
    std::string_view contents);
[[nodiscard]] std::vector<EvidenceRecord> read_evidence_file(
    const std::filesystem::path& path);

[[nodiscard]] CaseResults read_case_results_json(std::string_view contents);
[[nodiscard]] CaseResults read_case_results_file(
    const std::filesystem::path& path);
[[nodiscard]] std::string serialize_case_results(const CaseResults& results);

// The result file must be a complete, digest-current execution inventory for
// the suite. Recording may select a subset, but execution may not omit cases.
[[nodiscard]] std::vector<std::string> validate_case_results(
    const CaseResults& results, const SettingsConformance& suite);

// build_digests is keyed by host. A required host without an expected build
// digest fails the publication check rather than trusting a record's claim.
[[nodiscard]] EvidenceValidation validate_evidence(
    std::span<const EvidenceRecord> records, const SettingsConformance& suite,
    const std::map<std::string, std::string, std::less<>>& build_digests,
    std::span<const std::string> required_hosts);

} // namespace kova::conformance
