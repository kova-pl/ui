#include "evidence.hpp"

#include "kova/common/json.hpp"
#include "kova/common/sha256.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <set>
#include <stdexcept>
#include <utility>

namespace kova::conformance {
namespace {

namespace fs = std::filesystem;
using common::Json;
using common::JsonReader;

constexpr std::array<std::string_view, 7> kHosts{
    "sim", "web", "macos", "windows", "linux", "ios", "android",
};

[[noreturn]] void fail(std::string message) {
    throw std::runtime_error(std::move(message));
}

void require(bool condition, std::string_view diagnostic) {
    if (!condition) fail(std::string(diagnostic));
}

const Json::Object& object(const Json& value, std::string_view context,
                           std::initializer_list<std::string_view> required) {
    const auto* fields = std::get_if<Json::Object>(&value.value);
    require(fields != nullptr, std::string(context) + " is not an object");
    for (const auto field : required)
        require(fields->contains(field), std::string(context) + " is missing " +
                std::string(field));
    require(fields->size() == required.size(),
            std::string(context) + " has unknown members");
    return *fields;
}

const Json::Array& array(const Json& value, std::string_view context) {
    const auto* values = std::get_if<Json::Array>(&value.value);
    require(values != nullptr, std::string(context) + " is not an array");
    return *values;
}

std::string text(const Json& value, std::string_view context) {
    const auto* result = std::get_if<std::string>(&value.value);
    require(result != nullptr, std::string(context) + " is not a string");
    return *result;
}

bool valid_digest(std::string_view value) {
    return value.size() == 64 &&
        std::ranges::all_of(value, [](unsigned char ch) {
            return std::isdigit(ch) || (ch >= 'a' && ch <= 'f');
        });
}

bool valid_host(std::string_view host) {
    return std::ranges::find(kHosts, host) != kHosts.end();
}

bool valid_status(std::string_view status) {
    return status == "pass" || status == "fail" || status == "stale";
}

bool valid_approval(std::string_view approval) {
    return approval == "not_required" || approval == "approved" ||
           approval == "denied" || approval == "not_observed";
}

std::string quote(std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result = "\"";
    for (const unsigned char ch : value) {
        switch (ch) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b"; break;
            case '\t': result += "\\t"; break;
            case '\n': result += "\\n"; break;
            case '\f': result += "\\f"; break;
            case '\r': result += "\\r"; break;
            default:
                if (ch < 32) {
                    result += "\\u00";
                    result += hex[ch >> 4];
                    result += hex[ch & 15];
                } else {
                    result += static_cast<char>(ch);
                }
        }
    }
    result += '"';
    return result;
}

size_t expected_case_index(const SettingsConformance& suite, std::string_view case_id) {
    const auto found = std::ranges::find(suite.cases, case_id, &SettingsCase::id);
    return found == suite.cases.end() ? suite.cases.size()
                                      : static_cast<size_t>(found - suite.cases.begin());
}

bool approval_case(const SettingsConformance& suite, std::string_view case_id) {
    const auto index = expected_case_index(suite, case_id);
    return index != suite.cases.size() && suite.cases[index].requires_human_approval;
}

std::string record_name(std::string_view host, std::string_view case_id) {
    return std::string(host) + "/" + std::string(case_id);
}

uint64_t nonnegative(const Json& value, std::string_view context) {
    const auto result = value.number<uint64_t>();
    require(result.has_value(), std::string(context) + " is not a non-negative integer");
    return *result;
}

EvidenceRecord parse_record(const Json& json, size_t line) {
    object(json, "evidence record", {
        "schema", "input_digest", "build_digest", "policy_digest", "host",
        "case_id", "status", "approval", "trace",
    });
    require(text(json.at("schema"), "evidence schema") == "kova.ui.evidence.v1",
            "line " + std::to_string(line) + ": unsupported evidence schema");
    EvidenceRecord record;
    record.input_digest = text(json.at("input_digest"), "evidence input_digest");
    record.build_digest = text(json.at("build_digest"), "evidence build_digest");
    record.policy_digest = text(json.at("policy_digest"), "evidence policy_digest");
    require(valid_digest(record.input_digest),
            "line " + std::to_string(line) + ": invalid input_digest");
    require(valid_digest(record.build_digest),
            "line " + std::to_string(line) + ": invalid build_digest");
    require(valid_digest(record.policy_digest),
            "line " + std::to_string(line) + ": invalid policy_digest");
    record.host = text(json.at("host"), "evidence host");
    require(valid_host(record.host),
            "line " + std::to_string(line) + ": unknown host");
    record.case_id = text(json.at("case_id"), "evidence case_id");
    require(!record.case_id.empty(),
            "line " + std::to_string(line) + ": empty case_id");
    record.status = text(json.at("status"), "evidence status");
    require(valid_status(record.status),
            "line " + std::to_string(line) + ": invalid evidence status");
    record.approval = text(json.at("approval"), "evidence approval");
    require(valid_approval(record.approval),
            "line " + std::to_string(line) + ": invalid approval outcome");
    const auto& trace = object(json.at("trace"), "evidence trace", {
        "mount_ops", "relayout_nodes",
    });
    (void)trace;
    record.mount_ops = nonnegative(json.at("trace").at("mount_ops"),
                                   "evidence trace.mount_ops");
    record.relayout_nodes = nonnegative(json.at("trace").at("relayout_nodes"),
                                        "evidence trace.relayout_nodes");
    return record;
}

} // namespace

std::string compute_evidence_build_digest(
    std::string_view host, std::span<const uint8_t> host_build,
    const SettingsConformance& suite) {
    std::string canonical = "kova.ui.evidence.build.v1";
    const auto append = [&](std::string_view value) {
        canonical += '\0';
        canonical += std::to_string(value.size());
        canonical += '\0';
        canonical += value;
    };
    append(host);
    append(suite.input_digest);
    append({reinterpret_cast<const char*>(host_build.data()), host_build.size()});
    return common::sha256_hex(canonical);
}

EvidenceRecord make_evidence_record(
    std::string host, std::string case_id, std::string status, std::string approval,
    std::string build_digest, const SettingsConformance& suite,
    uint64_t mount_ops, uint64_t relayout_nodes) {
    return {
        .input_digest = suite.input_digest,
        .build_digest = std::move(build_digest),
        .policy_digest = suite.policy_digest,
        .host = std::move(host),
        .case_id = std::move(case_id),
        .status = std::move(status),
        .approval = std::move(approval),
        .mount_ops = mount_ops,
        .relayout_nodes = relayout_nodes,
    };
}

std::string serialize_evidence_record(const EvidenceRecord& record) {
    return "{\"schema\":\"kova.ui.evidence.v1\",\"input_digest\":" +
           quote(record.input_digest) + ",\"build_digest\":" +
           quote(record.build_digest) + ",\"policy_digest\":" +
           quote(record.policy_digest) + ",\"host\":" + quote(record.host) +
           ",\"case_id\":" + quote(record.case_id) + ",\"status\":" +
           quote(record.status) + ",\"approval\":" + quote(record.approval) +
           ",\"trace\":{\"mount_ops\":" +
           std::to_string(record.mount_ops) + ",\"relayout_nodes\":" +
           std::to_string(record.relayout_nodes) + "}}";
}

std::string serialize_evidence_jsonl(std::span<const EvidenceRecord> records) {
    std::string result;
    for (const auto& record : records) {
        result += serialize_evidence_record(record);
        result += '\n';
    }
    return result;
}

std::vector<EvidenceRecord> read_evidence_jsonl(std::string_view contents) {
    std::vector<EvidenceRecord> records;
    size_t line_number = 0;
    while (!contents.empty()) {
        const auto newline = contents.find('\n');
        auto line = contents.substr(0, newline);
        contents.remove_prefix(newline == std::string_view::npos
            ? contents.size() : newline + 1);
        ++line_number;
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string_view::npos) continue;
        const auto last = line.find_last_not_of(" \t\r");
        line = line.substr(first, last - first + 1);
        try {
            records.push_back(parse_record(JsonReader(line).read(), line_number));
        } catch (const std::runtime_error& error) {
            const auto message = std::string_view(error.what());
            if (message.starts_with("line ")) throw;
            fail("line " + std::to_string(line_number) + ": " + std::string(message));
        }
    }
    return records;
}

std::vector<EvidenceRecord> read_evidence_file(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) fail("cannot read " + path.string());
    const std::string contents{
        std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    return read_evidence_jsonl(contents);
}

CaseResults read_case_results_json(std::string_view contents) {
    const auto json = JsonReader(contents).read();
    object(json, "case result file", {
        "schema", "host", "input_digest", "view_digest", "policy_digest", "cases",
    });
    require(text(json.at("schema"), "case result schema") ==
                "kova.ui.case_results.v1",
            "unsupported case result schema");
    CaseResults result;
    result.host = text(json.at("host"), "case result host");
    require(valid_host(result.host), "case result file has an unknown host");
    result.input_digest = text(json.at("input_digest"), "case result input_digest");
    result.view_digest = text(json.at("view_digest"), "case result view_digest");
    result.policy_digest = text(json.at("policy_digest"), "case result policy_digest");
    require(valid_digest(result.input_digest) && valid_digest(result.view_digest) &&
                valid_digest(result.policy_digest),
            "case result file has an invalid digest");
    std::set<std::string> seen;
    for (const auto& source : array(json.at("cases"), "case results")) {
        object(source, "case result", {
            "case_id", "status", "approval", "trace",
        });
        CaseResult item;
        item.case_id = text(source.at("case_id"), "case result case_id");
        require(!item.case_id.empty(), "case result has an empty case_id");
        require(seen.insert(item.case_id).second,
                "case result file has duplicate case " + item.case_id);
        item.status = text(source.at("status"), "case result status");
        require(item.status == "pass" || item.status == "fail",
                "case result status must be pass or fail");
        item.approval = text(source.at("approval"), "case result approval");
        require(valid_approval(item.approval),
                "case result has an invalid approval outcome");
        const auto& trace = object(source.at("trace"), "case result trace", {
            "mount_ops", "relayout_nodes",
        });
        (void)trace;
        item.mount_ops = nonnegative(source.at("trace").at("mount_ops"),
                                     "case result trace.mount_ops");
        item.relayout_nodes = nonnegative(source.at("trace").at("relayout_nodes"),
                                          "case result trace.relayout_nodes");
        result.cases.push_back(std::move(item));
    }
    require(!result.cases.empty(), "case result file contains no cases");
    return result;
}

CaseResults read_case_results_file(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) fail("cannot read " + path.string());
    const std::string contents{
        std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    return read_case_results_json(contents);
}

std::string serialize_case_results(const CaseResults& results) {
    std::vector<const CaseResult*> cases;
    cases.reserve(results.cases.size());
    for (const auto& item : results.cases) cases.push_back(&item);
    std::ranges::sort(cases, {}, &CaseResult::case_id);
    std::string result =
        "{\"schema\":\"kova.ui.case_results.v1\",\"host\":" + quote(results.host) +
        ",\"input_digest\":" + quote(results.input_digest) +
        ",\"view_digest\":" + quote(results.view_digest) +
        ",\"policy_digest\":" + quote(results.policy_digest) + ",\"cases\":[";
    for (size_t i = 0; i < cases.size(); ++i) {
        if (i != 0) result += ',';
        const auto& item = *cases[i];
        result += "{\"case_id\":" + quote(item.case_id) + ",\"status\":" +
            quote(item.status) + ",\"approval\":" + quote(item.approval) +
            ",\"trace\":{\"mount_ops\":" + std::to_string(item.mount_ops) +
            ",\"relayout_nodes\":" + std::to_string(item.relayout_nodes) + "}}";
    }
    result += "]}";
    return result;
}

std::vector<std::string> validate_case_results(
    const CaseResults& results, const SettingsConformance& suite) {
    std::vector<std::string> errors;
    if (results.host.empty() || !valid_host(results.host))
        errors.push_back("case results have an unknown host");
    if (results.input_digest != suite.input_digest)
        errors.push_back("case results are for stale Settings inputs");
    if (results.view_digest != suite.view_digest)
        errors.push_back("case results are for a stale Settings view");
    if (results.policy_digest != suite.policy_digest)
        errors.push_back("case results are for a stale Settings policy");
    std::map<std::string_view, const CaseResult*> actual;
    for (const auto& item : results.cases) {
        if (!actual.emplace(item.case_id, &item).second)
            errors.push_back("duplicate case result: " + item.case_id);
        const auto found = std::ranges::find(suite.cases, item.case_id,
                                             &SettingsCase::id);
        if (found == suite.cases.end()) {
            errors.push_back("unknown case result: " + item.case_id);
            continue;
        }
        if (item.status == "pass" && item.approval != found->expected_approval)
            errors.push_back("case result approval outcome differs: " + item.case_id);
        if (found->max_mounts && item.mount_ops > *found->max_mounts)
            errors.push_back("case result exceeds the mount budget: " + item.case_id);
        if (found->max_relayouts &&
            item.relayout_nodes > *found->max_relayouts)
            errors.push_back("case result exceeds the relayout budget: " + item.case_id);
    }
    for (const auto& expected : suite.cases)
        if (!actual.contains(expected.id))
            errors.push_back("case results are missing: " + expected.id);
    return errors;
}

EvidenceValidation validate_evidence(
    std::span<const EvidenceRecord> records, const SettingsConformance& suite,
    const std::map<std::string, std::string, std::less<>>& build_digests,
    std::span<const std::string> required_hosts) {
    EvidenceValidation result;
    result.records = records.size();
    std::set<std::pair<std::string, std::string>> seen;
    for (const auto& record : records) {
        const auto name = record_name(record.host, record.case_id);
        if (!seen.emplace(record.host, record.case_id).second)
            result.errors.push_back("duplicate evidence: " + name);
        const auto case_index = expected_case_index(suite, record.case_id);
        if (case_index == suite.cases.size())
            result.errors.push_back("evidence has unknown Settings case: " + name);
        if (record.input_digest != suite.input_digest)
            result.errors.push_back("stale Settings input evidence: " + name);
        if (approval_case(suite, record.case_id) && record.policy_digest != suite.policy_digest)
            result.errors.push_back("stale approval evidence for policy change: " + name);
        else if (record.policy_digest != suite.policy_digest)
            result.errors.push_back("stale policy evidence: " + name);
        if (case_index != suite.cases.size()) {
            const auto& expected = suite.cases[case_index];
            if (record.status == "pass" &&
                record.approval != expected.expected_approval)
                result.errors.push_back(
                    "approval outcome differs from the verified case: " + name);
            if (expected.max_mounts &&
                record.mount_ops > *expected.max_mounts)
                result.errors.push_back(
                    "mount trace exceeds the verified case limit: " + name);
            if (expected.max_relayouts &&
                record.relayout_nodes > *expected.max_relayouts)
                result.errors.push_back(
                    "relayout trace exceeds the verified case limit: " + name);
        }
        const auto expected_build = build_digests.find(record.host);
        if (expected_build != build_digests.end() &&
            record.build_digest != expected_build->second)
            result.errors.push_back("stale build evidence: " + name);
        if (record.status == "stale")
            result.errors.push_back("stale evidence record: " + name);
    }

    for (const auto& host : required_hosts) {
        require(std::ranges::find(kHosts, host) != kHosts.end(),
                "unknown required evidence host " + host);
        const auto build = build_digests.find(host);
        if (build == build_digests.end()) {
            result.errors.push_back(
                "missing host build credentials for publication: " + std::string(host));
            continue;
        }
        for (const auto& expected : suite.cases) {
            const auto name = record_name(host, expected.id);
            const auto found = std::ranges::find_if(records, [&](const auto& record) {
                return record.host == host && record.case_id == expected.id;
            });
            if (found == records.end()) {
                result.errors.push_back(
                    (expected.requires_human_approval
                        ? "missing approval evidence: " : "missing evidence: ") + name);
                continue;
            }
            if (found->status != "pass")
                result.errors.push_back(
                    (expected.requires_human_approval
                        ? "approval evidence is not current: " : "case did not pass: ") + name);
            if (found->build_digest != build->second)
                result.errors.push_back("build digest is not current: " + name);
            if (found->policy_digest != suite.policy_digest)
                result.errors.push_back(
                    (expected.requires_human_approval
                        ? "approval policy is not current: " : "policy digest is not current: ") +
                    name);
        }
    }
    return result;
}

} // namespace kova::conformance
