#include "kova_client.hpp"

#include "evidence.hpp"
#include "settings_suite.hpp"

#include "kova/common/json.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

namespace fs = std::filesystem;
using kova::ui_tool::Arguments;
using kova::ui_tool::ProcessOutput;
using kova::ui_tool::run_process;

void check(bool condition, std::string_view message = {},
           const std::source_location at = std::source_location::current()) {
    if (condition) return;
    std::cerr << at.file_name() << ':' << at.line() << ": "
              << (message.empty() ? "check failed" : message) << '\n';
    std::exit(EXIT_FAILURE);
}

std::string read_text(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    check(input.is_open(), "open verification artifact");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write_text(const fs::path& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.close();
    check(output.good(), "write verification artifact");
}

class Scratch {
public:
    Scratch() {
        std::random_device random;
        for (int attempt = 0; attempt < 32; ++attempt) {
            path = fs::temp_directory_path() /
                ("kova-ui-verify-cli-" + std::to_string(random()) + "-" +
                 std::to_string(random()));
            if (fs::create_directory(path)) break;
        }
        check(!path.empty() && fs::is_directory(path), "create verify scratch");
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    fs::path path;
};

void expect_json(const ProcessOutput& output) {
    const auto reply = kova::common::JsonReader(output.out).read();
    check(std::holds_alternative<kova::common::Json::Object>(reply.at("evidence").value),
          "JSON evidence must be an object");
    check(std::holds_alternative<kova::common::Json::Array>(reply.at("errors").value),
          "JSON errors must be an array");
}

void expect_success(const ProcessOutput& output) {
    check(output.status == 0, output.err + output.out);
    const auto reply = kova::common::JsonReader(output.out).read();
    check(reply.at("ok").flag(), output.out);
    expect_json(output);
}

void expect_failure(const ProcessOutput& output, std::string_view diagnostic,
                    int status = 1) {
    check(output.status == status, output.out + output.err);
    expect_json(output);
    const auto reply = kova::common::JsonReader(output.out).read();
    check(!reply.at("ok").flag(), output.out);
    bool found = false;
    for (const auto& error : reply.at("errors").items())
        if (error.text().find(diagnostic) != std::string::npos) found = true;
    check(found, output.out + output.err);
}

kova::conformance::CaseResults case_results(
    const kova::conformance::SettingsConformance& suite, std::string host) {
    kova::conformance::CaseResults results{
        .host = std::move(host),
        .input_digest = suite.input_digest,
        .view_digest = suite.view_digest,
        .policy_digest = suite.policy_digest,
    };
    for (const auto& item : suite.cases) {
        results.cases.push_back({
            .case_id = item.id,
            .status = "pass",
            .approval = item.expected_approval,
            .mount_ops = item.id == "settings_page.switch_trace" ? 1u : 0u,
            .relayout_nodes = 0,
        });
    }
    return results;
}

void write_results(const fs::path& path,
                   const kova::conformance::CaseResults& results) {
    write_text(path, kova::conformance::serialize_case_results(results) + "\n");
}

} // namespace

int main(int argc, char** argv) {
    check(argc == 2, "usage: test_ui_verify_cli <kova-ui>");
    const fs::path cli = fs::absolute(argv[1]);
    const fs::path fixtures = fs::path(KOVA_UI_SOURCE_DIR) / "conformance/fixtures";
    const auto suite = kova::conformance::verify_settings_suite(fixtures);
    Scratch scratch;
    const auto evidence = scratch.path / "ui-evidence.jsonl";
    const auto partial_evidence = scratch.path / "partial-evidence.jsonl";
    const auto results_path = scratch.path / "sim-results.json";
    const auto web_results_path = scratch.path / "web-results.json";
    const auto over_budget_path = scratch.path / "over-budget.json";
    write_results(results_path, case_results(suite, "sim"));
    write_results(web_results_path, case_results(suite, "web"));
    auto over_budget = case_results(suite, "sim");
    for (auto& item : over_budget.cases)
        if (item.case_id == "settings_page.switch_trace") item.mount_ops = 3;
    write_results(over_budget_path, over_budget);

    const auto results_arg = "sim=" + results_path.string();
    const auto binary_arg = "sim=" + cli.string();
    const Arguments base{"verify", "--fixtures", fixtures.string(),
                         "--evidence", evidence.string(), "--format=json"};
    auto full_record = base;
    full_record.insert(full_record.end(), {
        "--case-results", results_arg, "--record-host", "sim",
        "--host-binary", binary_arg,
    });
    expect_success(run_process(cli, full_record));
    check(fs::exists(evidence), "verify did not write evidence");
    check(read_text(evidence).find("\"input_digest\":\"" + suite.input_digest + "\"") !=
              std::string::npos,
          "evidence is not bound to the Settings input digest");

    auto publish = base;
    publish.insert(publish.end(), {"--host-binary", binary_arg,
                                   "--require-hosts", "sim"});
    expect_success(run_process(cli, publish));

    const auto complete_store = read_text(evidence);
    auto partial_record = base;
    partial_record.insert(partial_record.end(), {
        "--case-results", results_arg, "--record-host", "sim",
        "--record-case", "settings_page.snapshot", "--host-binary", binary_arg,
    });
    expect_success(run_process(cli, partial_record));
    check(read_text(evidence) == complete_store,
          "partial upsert changed unaffected evidence");

    auto empty_gate = base;
    empty_gate.insert(empty_gate.end(), {"--require-hosts="});
    expect_failure(run_process(cli, empty_gate),
                   "--require-hosts requires at least one valid host", 2);

    auto invalid_host = base;
    invalid_host.insert(invalid_host.end(), {"--require-hosts", "bogus"});
    expect_failure(run_process(cli, invalid_host),
                   "unknown evidence host 'bogus'", 2);

    auto missing_credentials = base;
    missing_credentials.insert(missing_credentials.end(),
        {"--host-binary", binary_arg, "--require-hosts", "sim,web"});
    expect_failure(run_process(cli, missing_credentials),
                   "missing host build credentials for publication: web");

    auto conflict = base;
    conflict.insert(conflict.end(), {
        "--case-results", results_arg, "--record-host", "sim",
        "--host-binary", binary_arg,
        "--host-build-digest",
        "sim=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    });
    expect_failure(run_process(cli, conflict),
                   "--host-build-digest conflicts with --host-binary for sim", 2);

    const Arguments partial_args{"verify", "--fixtures", fixtures.string(),
                                 "--evidence", partial_evidence.string(),
                                 "--format=json"};
    auto one_case = partial_args;
    one_case.insert(one_case.end(), {
        "--case-results", results_arg, "--record-host", "sim",
        "--record-case", "settings_page.snapshot", "--host-binary", binary_arg,
    });
    expect_success(run_process(cli, one_case));
    const auto partial_store = read_text(partial_evidence);
    auto blocked_update = partial_args;
    blocked_update.insert(blocked_update.end(), {
        "--case-results", results_arg, "--record-host", "sim",
        "--record-case", "settings_page.snapshot", "--host-binary", binary_arg,
        "--require-hosts", "sim",
    });
    expect_failure(run_process(cli, blocked_update), "missing evidence");
    check(read_text(partial_evidence) == partial_store,
          "failed publication overwrote the partial evidence store");

    auto over_budget_record = base;
    over_budget_record.insert(over_budget_record.end(), {
        "--case-results", "sim=" + over_budget_path.string(),
        "--record-host", "sim", "--record-case", "settings_page.switch_trace",
        "--host-binary", binary_arg,
    });
    expect_failure(run_process(cli, over_budget_record),
                   "case result exceeds the mount budget");
    check(read_text(evidence) == complete_store,
          "invalid trace measurements overwrote the evidence store");

    auto wrong_host = base;
    wrong_host.insert(wrong_host.end(), {
        "--case-results", "sim=" + web_results_path.string(),
        "--record-host", "sim", "--host-binary", binary_arg,
    });
    expect_failure(run_process(cli, wrong_host), "case result host mismatch");

    auto missing_web = base;
    missing_web.insert(missing_web.end(), {
        "--case-results", "web=" + web_results_path.string(),
        "--record-host", "web",
    });
    expect_failure(run_process(cli, missing_web),
                   "missing host build credentials for --record-host web");

    auto external_digest = base;
    external_digest.insert(external_digest.end(), {
        "--case-results", results_arg, "--record-host", "sim",
        "--host-build-digest",
        "sim=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "--require-hosts", "sim",
    });
    expect_success(run_process(cli, external_digest));

    auto stale = read_text(evidence);
    const auto digest = stale.find("\"policy_digest\":\"");
    check(digest != std::string::npos, "evidence policy digest is missing");
    stale.replace(digest + std::string("\"policy_digest\":\"").size(), 64,
                  std::string(64, 'a'));
    write_text(evidence, stale);
    auto stale_publish = base;
    stale_publish.insert(stale_publish.end(), {
        "--host-build-digest",
        "sim=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "--require-hosts", "sim",
    });
    expect_failure(run_process(cli, stale_publish),
                   "stale approval evidence for policy change");
    return 0;
}
