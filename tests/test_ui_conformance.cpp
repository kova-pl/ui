#include "evidence.hpp"
#include "settings_suite.hpp"

#include "kova/common/sha256.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

namespace fs = std::filesystem;

void check(bool condition, std::string_view message = {},
           const std::source_location at = std::source_location::current()) {
    if (condition) return;
    std::cerr << at.file_name() << ':' << at.line() << ": "
              << (message.empty() ? "check failed" : message) << '\n';
    std::exit(EXIT_FAILURE);
}

std::string read_text(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    check(input.is_open(), "open fixture");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write_text(const fs::path& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.close();
    check(output.good(), "write fixture");
}

std::string replace_once(std::string text, std::string_view from, std::string_view to) {
    const auto position = text.find(from);
    check(position != std::string::npos, "fixture mutation target is absent");
    text.replace(position, from.size(), to);
    return text;
}

class FixtureCopy {
public:
    FixtureCopy() {
        std::random_device random;
        for (int attempt = 0; attempt < 32; ++attempt) {
            path = fs::temp_directory_path() /
                ("kova-ui-conformance-" + std::to_string(random()) + "-" +
                 std::to_string(random()));
            if (fs::create_directory(path)) break;
        }
        check(!path.empty() && fs::is_directory(path), "create fixture copy");
        fs::copy(fs::path(KOVA_UI_SOURCE_DIR) / "conformance/fixtures", path,
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    }
    ~FixtureCopy() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    FixtureCopy(const FixtureCopy&) = delete;
    FixtureCopy& operator=(const FixtureCopy&) = delete;

    fs::path fixture(std::string_view name) const { return path / name; }
    fs::path path;
};

void expect_failure(const fs::path& path, std::string_view diagnostic) {
    try {
        (void)kova::conformance::verify_settings_suite(path);
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).find(diagnostic) != std::string_view::npos,
              error.what());
        return;
    }
    check(false, "mutated suite unexpectedly verified");
}

void test_policy_change_invalidates_sidecar() {
    {
        FixtureCopy copy;
        const auto view_path = copy.fixture("settings_page.view.json");
        auto view = read_text(view_path);
        view = replace_once(std::move(view),
            R"("kind": "input", "label": "Project name", "value": "Kova UI")",
            R"("kind": "input", "label": "Project name", "policy": "Confirm", "confirmation_prompt": "Change project name?", "value": "Kova UI")");
        write_text(view_path, view);
        const auto manifest_path = copy.fixture("settings_page.agent.v1.json");
        auto manifest = read_text(manifest_path);
        manifest = replace_once(std::move(manifest),
            "5ac498b9cf9155668cfedc56c50d58667e8aac397ec622d336e095c440dafb4b",
            kova::common::sha256_hex(view));
        write_text(manifest_path, manifest);
        expect_failure(copy.path, "policy differs for d:2:1");
    }
    {
        FixtureCopy copy;
        const auto view_path = copy.fixture("settings_page.view.json");
        auto view = read_text(view_path);
        view = replace_once(std::move(view),
            R"("kind": "input", "label": "Billing email", "policy": "Redact")",
            R"("kind": "input", "label": "Billing email", "policy": "Secret")");
        write_text(view_path, view);
        const auto manifest_path = copy.fixture("settings_page.agent.v1.json");
        auto manifest = read_text(manifest_path);
        manifest = replace_once(std::move(manifest),
            "5ac498b9cf9155668cfedc56c50d58667e8aac397ec622d336e095c440dafb4b",
            kova::common::sha256_hex(view));
        write_text(manifest_path, manifest);
        expect_failure(copy.path, "policy differs for d:2:3");
    }
    {
        FixtureCopy copy;
        const auto manifest_path = copy.fixture("settings_page.agent.v1.json");
        auto manifest = read_text(manifest_path);
        manifest = replace_once(std::move(manifest),
            R"("policy_kind": "Allow")", R"("policy_kind": "Secret")");
        write_text(manifest_path, manifest);
        expect_failure(copy.path, "schema_digest mismatch");
    }
    {
        FixtureCopy copy;
        const auto view_path = copy.fixture("settings_page.view.json");
        write_text(view_path, read_text(view_path) + "\n");
        expect_failure(copy.path, "view_digest mismatch");
    }
}

void test_snapshot_requires_complete_active_inventory() {
    {
        FixtureCopy copy;
        const auto snapshot_path = copy.fixture("settings_snapshot.expected.json");
        auto snapshot = read_text(snapshot_path);
        snapshot = replace_once(std::move(snapshot), R"(    {
      "ref": "c5",
      "component": "button",
      "label": "Reset project",
      "section_chain": ["General"],
      "policy_kind": "Deny",
      "actions": []
    },
)", "");
        write_text(snapshot_path, snapshot);
        expect_failure(copy.path, "snapshot entry inventory differs");
    }
    {
        FixtureCopy copy;
        const auto snapshot_path = copy.fixture("settings_snapshot.expected.json");
        auto snapshot = read_text(snapshot_path);
        snapshot = replace_once(std::move(snapshot), R"("value": "Kova UI")",
                                R"("value": "A different view")");
        write_text(snapshot_path, snapshot);
        expect_failure(copy.path, "snapshot entry differs at value");
    }
}

void test_trajectory_replays_decisions_state_and_history() {
    {
        FixtureCopy copy;
        const auto trajectory_path = copy.fixture("settings_trajectory.expected.json");
        auto trajectory = read_text(trajectory_path);
        trajectory = replace_once(std::move(trajectory),
            R"({ "op": "reject", "source": "human", "turn_id": 1, "index": 1 })",
            R"({ "op": "approve", "source": "human", "turn_id": 1, "index": 1 })");
        write_text(trajectory_path, trajectory);
        expect_failure(copy.path, "approved trajectory produced approval_denied");
    }
    {
        FixtureCopy copy;
        const auto trajectory_path = copy.fixture("settings_trajectory.expected.json");
        auto trajectory = read_text(trajectory_path);
        trajectory = replace_once(std::move(trajectory),
            R"("project_name": "Agent project")",
            R"("project_name": "Wrong state")");
        write_text(trajectory_path, trajectory);
        expect_failure(copy.path, "trajectory state.project_name differs");
    }
    {
        FixtureCopy copy;
        const auto trajectory_path = copy.fixture("settings_trajectory.expected.json");
        auto trajectory = read_text(trajectory_path);
        trajectory = replace_once(std::move(trajectory),
            R"("previous": "Kova UI", "value": "Agent project")",
            R"("previous": "Kova UI", "value": "Wrong history")");
        write_text(trajectory_path, trajectory);
        expect_failure(copy.path, "history differs at value");
    }
    {
        FixtureCopy copy;
        const auto trajectory_path = copy.fixture("settings_trajectory.expected.json");
        auto trajectory = read_text(trajectory_path);
        trajectory = replace_once(std::move(trajectory),
            R"("reveal_decision": "allow")", R"("reveal_decision": "deny")");
        write_text(trajectory_path, trajectory);
        expect_failure(copy.path, "trajectory receipt ok differs from replayed outcome");
    }
    {
        FixtureCopy copy;
        const auto trajectory_path = copy.fixture("settings_trajectory.expected.json");
        auto trajectory = read_text(trajectory_path);
        trajectory = replace_once(std::move(trajectory),
            R"("reveal_decision": "allow")", R"("reveal_decision": "cancel")");
        write_text(trajectory_path, trajectory);
        expect_failure(copy.path, "trajectory receipt ok differs from replayed outcome");
    }
    {
        FixtureCopy copy;
        const auto trajectory_path = copy.fixture("settings_trajectory.expected.json");
        auto trajectory = read_text(trajectory_path);
        trajectory = replace_once(std::move(trajectory),
            R"("ok": true,)", R"("ok": false,)");
        write_text(trajectory_path, trajectory);
        expect_failure(copy.path, "trajectory receipt ok differs from replayed outcome");
    }
    {
        FixtureCopy copy;
        const auto trajectory_path = copy.fixture("settings_trajectory.expected.json");
        auto trajectory = read_text(trajectory_path);
        trajectory = replace_once(std::move(trajectory),
            R"("failed_step": { "index": 0, "code": "stale_ref" })",
            R"("failed_step": { "index": 1, "code": "stale_ref" })");
        write_text(trajectory_path, trajectory);
        expect_failure(copy.path,
                       "trajectory receipt failed_step differs from replayed outcome");
    }
    {
        FixtureCopy copy;
        const auto trajectory_path = copy.fixture("settings_trajectory.expected.json");
        auto trajectory = read_text(trajectory_path);
        trajectory = replace_once(std::move(trajectory),
            R"("failed_step": { "index": 0, "code": "stale_ref" })",
            R"("failed_step": { "index": 0, "code": "policy_denied" })");
        write_text(trajectory_path, trajectory);
        expect_failure(copy.path,
                       "trajectory receipt failed_step differs from replayed outcome");
    }
    {
        FixtureCopy copy;
        const auto trajectory_path = copy.fixture("settings_trajectory.expected.json");
        auto trajectory = read_text(trajectory_path);
        trajectory = replace_once(std::move(trajectory),
            R"({ "index": 1, "section_chain": ["Members"] })",
            R"({ "index": 0, "section_chain": ["Members"] })");
        write_text(trajectory_path, trajectory);
        expect_failure(copy.path,
                       "trajectory receipt reveals differ from replayed outcome");
    }
}

std::vector<kova::conformance::EvidenceRecord> evidence_for(
    const kova::conformance::SettingsConformance& suite,
    std::string_view host, std::string_view build_digest) {
    std::vector<kova::conformance::EvidenceRecord> records;
    for (const auto& item : suite.cases) {
        records.push_back(kova::conformance::make_evidence_record(
            std::string(host), item.id, "pass", item.expected_approval,
            std::string(build_digest), suite));
    }
    return records;
}

void expect_evidence_error(
    const kova::conformance::EvidenceValidation& validation,
    std::string_view diagnostic) {
    check(!validation.ok(), "invalid evidence unexpectedly verified");
    check(std::ranges::any_of(validation.errors, [&](const std::string& error) {
              return error.find(diagnostic) != std::string::npos;
          }),
          validation.errors.empty() ? "no evidence diagnostic" : validation.errors.front());
}

void test_evidence_policy_and_approval_invalidation() {
    using namespace kova::conformance;
    const auto suite = verify_settings_suite(
        fs::path(KOVA_UI_SOURCE_DIR) / "conformance/fixtures");
    const std::string host_build = "simulator-binary-v1";
    const auto build_digest = compute_evidence_build_digest(
        "sim", std::span(reinterpret_cast<const uint8_t*>(host_build.data()),
                         host_build.size()), suite);
    auto records = evidence_for(suite, "sim", build_digest);
    const std::map<std::string, std::string, std::less<>> current{{"sim", build_digest}};
    const std::vector<std::string> required{"sim"};

    const auto valid = validate_evidence(records, suite, current, required);
    check(valid.ok(), valid.errors.empty() ? "evidence failed" : valid.errors.front());

    const auto jsonl = serialize_evidence_jsonl(records);
    const auto round_trip = read_evidence_jsonl(jsonl);
    check(round_trip.size() == records.size());
    check(round_trip.front().case_id == records.front().case_id &&
          round_trip.front().build_digest == build_digest);

    auto stale_policy = records;
    for (auto& record : stale_policy)
        if (record.case_id == "settings_page.approve_and_undo")
            record.policy_digest =
                "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const auto stale_policy_result = validate_evidence(
        stale_policy, suite, current, required);
    expect_evidence_error(stale_policy_result, "stale approval evidence for policy change");

    auto stale_build = records;
    stale_build.front().build_digest =
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    expect_evidence_error(validate_evidence(stale_build, suite, current, required),
                          "stale build evidence");

    auto stale_input = records;
    stale_input.front().input_digest =
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    expect_evidence_error(validate_evidence(stale_input, suite, current, required),
                          "stale Settings input evidence");

    auto stale_status = records;
    stale_status.front().status = "stale";
    expect_evidence_error(validate_evidence(stale_status, suite, current, required),
                          "stale evidence record");

    auto missing = records;
    std::erase_if(missing, [](const auto& record) {
        return record.case_id == "settings_page.approve_and_undo";
    });
    expect_evidence_error(validate_evidence(missing, suite, current, required),
                          "missing approval evidence");

    auto duplicate = records;
    duplicate.push_back(records.front());
    expect_evidence_error(validate_evidence(duplicate, suite, current, required),
                          "duplicate evidence");

    auto over_budget = records;
    for (auto& record : over_budget)
        if (record.case_id == "settings_page.switch_trace") {
            record.mount_ops = 3;
            record.relayout_nodes = 1;
        }
    expect_evidence_error(validate_evidence(over_budget, suite, current, required),
                          "mount trace exceeds the verified case limit");

    const auto missing_credentials = validate_evidence(
        records, suite, std::map<std::string, std::string, std::less<>>{}, required);
    expect_evidence_error(missing_credentials,
                          "missing host build credentials for publication");

    auto changed_policy = suite;
    changed_policy.policy_digest =
        "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
    expect_evidence_error(validate_evidence(records, changed_policy, current, required),
                          "approval evidence for policy change");

    try {
        (void)read_evidence_jsonl(
            R"({"schema":"kova.ui.evidence.v1","input_digest":"short","build_digest":"short","policy_digest":"bad","host":"sim","case_id":"x","status":"pass","approval":"not_required","trace":{"mount_ops":0,"relayout_nodes":0}})");
        check(false, "malformed evidence parsed");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).starts_with("line 1:"));
    }
}

} // namespace

int main() {
    using namespace kova::conformance;
    const auto suite = verify_settings_suite(
        std::filesystem::path(KOVA_UI_SOURCE_DIR) / "conformance/fixtures");
    check(suite.view_digest ==
          "5ac498b9cf9155668cfedc56c50d58667e8aac397ec622d336e095c440dafb4b");
    check(suite.policy_digest ==
          "2f579a47b814b23c0ad0ff71015ce0215fab8bcdcceb25629e14b5ebe299ede5");
    check(suite.cases.size() == 7);
    check(suite.cases.front().id == "settings_page.snapshot");
    check(suite.cases.back().id == "settings_page.switch_trace");
    check(suite.cases.back().max_mounts == 2);
    check(suite.cases.back().max_relayouts == 0);
    check(std::ranges::any_of(suite.cases, [](const auto& item) {
        return item.id == "settings_page.approve_and_undo" &&
            item.requires_human_approval && item.expected_approval == "approved";
    }));
    check(suite.required_hosts ==
          std::vector<std::string>{"sim", "web", "macos", "windows"});
    test_policy_change_invalidates_sidecar();
    test_snapshot_requires_complete_active_inventory();
    test_trajectory_replays_decisions_state_and_history();
    test_evidence_policy_and_approval_invalidation();
    std::cout << "Settings conformance suite verified: "
              << suite.policy_digest << '\n';
}
