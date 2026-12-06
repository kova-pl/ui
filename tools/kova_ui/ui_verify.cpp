#include "ui_verify.hpp"

#include "evidence.hpp"
#include "settings_suite.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace kova::ui_tool {
namespace {

namespace fs = std::filesystem;
using conformance::CaseResult;
using conformance::CaseResults;
using conformance::EvidenceRecord;
using conformance::SettingsConformance;

constexpr std::string_view kUsage =
    "usage: kova-ui verify [options]\n"
    "\n"
    "  --fixtures <dir>             Settings fixture directory\n"
    "  --evidence <file>            Evidence JSONL store (default: user state directory)\n"
    "  --case-results <host=file>   Executed case results for --record-host\n"
    "  --record-host <host>         Upsert evidence from executed case results\n"
    "  --record-case <case_id>      Limit recording to one executed case (repeatable)\n"
    "  --host-binary <host=path>    Bind evidence to the exact host executable bytes\n"
    "  --host-build-digest <h=hex>  Supply an externally computed build digest\n"
    "  --require-hosts <list>       Publication gate: comma-separated host coverage\n"
    "  --format <text|json>         Output format (default: text)\n";

struct Options {
    fs::path fixtures;
    fs::path evidence;
    std::vector<std::string> record_hosts;
    std::vector<std::string> record_cases;
    std::vector<std::string> required_hosts;
    std::map<std::string, std::string, std::less<>> binaries;
    std::map<std::string, std::string, std::less<>> build_digests;
    std::map<std::string, fs::path, std::less<>> result_files;
    std::string format = "text";
};

struct Report {
    std::optional<SettingsConformance> suite;
    fs::path evidence;
    bool present = false;
    size_t records = 0;
    std::vector<std::string> recorded_hosts;
    std::vector<std::string> required_hosts;
    std::string coverage = "none";
    std::vector<std::string> errors;
};

std::string json_quote(std::string_view value) {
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

std::string json_array(const auto& values, auto encode) {
    std::string result = "[";
    for (const auto& value : values) {
        if (result.size() != 1) result += ',';
        result += encode(value);
    }
    result += ']';
    return result;
}

std::vector<std::string> split_hosts(std::string_view value) {
    std::vector<std::string> hosts;
    while (!value.empty()) {
        const auto comma = value.find(',');
        auto host = value.substr(0, comma);
        value.remove_prefix(comma == std::string_view::npos ? value.size() : comma + 1);
        const auto first = host.find_first_not_of(" \t");
        const auto last = host.find_last_not_of(" \t");
        if (first == std::string_view::npos) continue;
        host = host.substr(first, last - first + 1);
        if (std::ranges::find(hosts, host) == hosts.end())
            hosts.emplace_back(host);
    }
    return hosts;
}

std::pair<std::string, std::string> parse_assignment(
    std::string_view value, std::string_view option) {
    const auto equals = value.find('=');
    if (equals == std::string_view::npos || equals == 0 || equals + 1 == value.size())
        throw std::invalid_argument("invalid " + std::string(option));
    return {std::string(value.substr(0, equals)),
            std::string(value.substr(equals + 1))};
}

std::string read_binary(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read host binary " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::string environment(std::string_view name) {
    if (const auto* value = std::getenv(std::string(name).c_str())) return value;
    return {};
}

std::optional<fs::path> installed_fixture_root(const fs::path& executable) {
    if (const auto configured = environment("KOVA_UI_FIXTURES"); !configured.empty())
        return configured;
    std::error_code error;
    const auto directory = fs::weakly_canonical(executable, error).parent_path();
    if (error) return std::nullopt;
    for (const auto& candidate : {
             directory / "share/kova-ui/conformance/fixtures",
             directory.parent_path() / "share/kova-ui/conformance/fixtures",
         }) {
        if (fs::is_directory(candidate, error) && !error) return candidate;
        error.clear();
    }
    return std::nullopt;
}

fs::path default_evidence_path() {
    if (const auto configured = environment("KOVA_UI_EVIDENCE"); !configured.empty())
        return configured;
    if (const auto cache = environment("KOVA_CACHE_DIR"); !cache.empty())
        return fs::path(cache) / "ui-evidence.jsonl";
    if (const auto state = environment("XDG_STATE_HOME"); !state.empty())
        return fs::path(state) / "kova-ui/ui-evidence.jsonl";
#ifdef _WIN32
    if (const auto local = environment("LOCALAPPDATA"); !local.empty())
        return fs::path(local) / "kova-ui/ui-evidence.jsonl";
#else
    if (const auto home = environment("HOME"); !home.empty())
        return fs::path(home) / ".local/state/kova-ui/ui-evidence.jsonl";
#endif
    return fs::current_path() / ".kova-cache/ui-evidence.jsonl";
}

bool valid_digest(std::string_view digest) {
    return digest.size() == 64 &&
        std::ranges::all_of(digest, [](unsigned char ch) {
            return std::isdigit(ch) || (ch >= 'a' && ch <= 'f');
        });
}

bool valid_host(std::string_view host) {
    static constexpr std::array hosts{
        "sim", "web", "macos", "windows", "linux", "ios", "android",
    };
    return std::ranges::find(hosts, host) != hosts.end();
}

bool requested_json(std::span<const std::string> args) {
    for (size_t i = 0; i < args.size(); ++i) {
        const auto arg = std::string_view(args[i]);
        if (arg == "--format=json") return true;
        if (arg == "--format" && i + 1 < args.size() && args[i + 1] == "json")
            return true;
    }
    return false;
}

std::optional<fs::path> requested_evidence(std::span<const std::string> args) {
    for (size_t i = 0; i < args.size(); ++i) {
        const auto arg = std::string_view(args[i]);
        if (arg.starts_with("--evidence="))
            return fs::path(arg.substr(std::string_view("--evidence=").size()));
        if (arg == "--evidence" && i + 1 < args.size()) return fs::path(args[i + 1]);
    }
    return std::nullopt;
}

std::string host_digest(
    const std::string& host,
    const std::map<std::string, std::string, std::less<>>& binaries,
    const std::map<std::string, std::string, std::less<>>& digests,
    const SettingsConformance& suite) {
    if (const auto digest = digests.find(host); digest != digests.end())
        return digest->second;
    if (const auto binary = binaries.find(host); binary != binaries.end()) {
        const auto bytes = read_binary(binary->second);
        return conformance::compute_evidence_build_digest(
            host,
            std::span(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()),
            suite);
    }
    return {};
}

void write_evidence_store(const fs::path& path,
                          const std::vector<EvidenceRecord>& records) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << conformance::serialize_evidence_jsonl(records);
    output.close();
    if (!output) throw std::runtime_error("cannot write evidence " + path.string());
}

std::string report_json(bool ok, const Report& report) {
    const auto suite_text = [&](auto member) -> std::string {
        return report.suite ? json_quote((*report.suite).*member) : "\"\"";
    };
    std::string result = "{\"ok\":";
    result += ok ? "true" : "false";
    result += ",\"suite\":";
    result += report.suite ? "\"settings_page\"" : "\"\"";
    result += ",\"view_digest\":" + suite_text(&SettingsConformance::view_digest);
    result += ",\"policy_digest\":" + suite_text(&SettingsConformance::policy_digest);
    result += ",\"input_digest\":" + suite_text(&SettingsConformance::input_digest);
    result += ",\"cases\":";
    if (report.suite)
        result += json_array(report.suite->cases, [](const auto& item) {
            return json_quote(item.id);
        });
    else
        result += "[]";
    result += ",\"evidence\":{\"path\":" + json_quote(report.evidence.string()) +
        ",\"present\":" + (report.present ? "true" : "false") +
        ",\"records\":" + std::to_string(report.records) +
        ",\"recorded_hosts\":" +
        json_array(report.recorded_hosts, json_quote) +
        ",\"required_hosts\":" +
        json_array(report.required_hosts, json_quote) +
        ",\"coverage\":" + json_quote(report.coverage) +
        "},\"errors\":" + json_array(report.errors, json_quote) + "}";
    return result;
}

void print_failure(const Report& report, bool json) {
    if (json) {
        std::cout << report_json(false, report) << '\n';
        return;
    }
    std::cerr << "Settings conformance: FAIL\n";
    for (const auto& error : report.errors) std::cerr << "  " << error << '\n';
}

void print_success(const Report& report, bool json, bool recorded) {
    if (json) {
        std::cout << report_json(true, report) << '\n';
        return;
    }
    std::cout << "Settings conformance: PASS\n";
    if (report.suite) {
        std::cout << "view_digest: " << report.suite->view_digest << '\n'
                  << "policy_digest: " << report.suite->policy_digest << '\n'
                  << "cases: " << report.suite->cases.size() << '\n';
    }
    if (recorded) {
        std::cout << "recorded: " << json_array(report.recorded_hosts, json_quote)
                  << '\n';
        std::cout << "coverage: " << report.coverage << '\n';
    }
    if (report.present)
        std::cout << "evidence: " << report.records << " record(s) at "
                  << report.evidence.string() << '\n';
    else
        std::cout << "evidence: not present\n";
    if (!report.required_hosts.empty())
        std::cout << "required_hosts: "
                  << json_array(report.required_hosts, json_quote) << '\n';
}

Options parse_options(std::span<const std::string> args, const fs::path& executable) {
    Options options;
    if (const auto installed = installed_fixture_root(executable))
        options.fixtures = *installed;
    options.evidence = default_evidence_path();
    std::set<std::string> seen_record_hosts;
    std::set<std::string> seen_required_hosts;
    bool seen_format = false;
    for (size_t i = 0; i < args.size(); ++i) {
        auto arg = std::string_view(args[i]);
        std::optional<std::string_view> inline_value;
        if (arg.starts_with("--")) {
            const auto equals = arg.find('=');
            if (equals != std::string_view::npos) {
                inline_value = arg.substr(equals + 1);
                arg = arg.substr(0, equals);
            }
        }
        const auto value = [&](std::string_view option) -> std::string {
            if (inline_value) return std::string(*inline_value);
            if (++i == args.size())
                throw std::invalid_argument("missing value for " + std::string(option));
            return args[i];
        };
        if (arg == "--fixtures") {
            options.fixtures = value(arg);
        } else if (arg == "--evidence") {
            options.evidence = value(arg);
        } else if (arg == "--record-host") {
            const auto host = value(arg);
            if (!valid_host(host))
                throw std::invalid_argument("unknown evidence host '" + host + "'");
            if (!seen_record_hosts.insert(host).second)
                throw std::invalid_argument("duplicate --record-host " + host);
            options.record_hosts.push_back(host);
        } else if (arg == "--record-case") {
            const auto case_id = value(arg);
            if (std::ranges::find(options.record_cases, case_id) ==
                options.record_cases.end())
                options.record_cases.push_back(case_id);
        } else if (arg == "--case-results") {
            auto [host, path] = parse_assignment(value(arg), arg);
            if (!valid_host(host))
                throw std::invalid_argument("unknown evidence host '" + host + "'");
            if (!options.result_files.emplace(std::move(host), std::move(path)).second)
                throw std::invalid_argument("duplicate --case-results host");
        } else if (arg == "--host-binary") {
            auto [host, path] = parse_assignment(value(arg), arg);
            if (!valid_host(host))
                throw std::invalid_argument("unknown evidence host '" + host + "'");
            if (!options.binaries.emplace(std::move(host), std::move(path)).second)
                throw std::invalid_argument("duplicate --host-binary host");
        } else if (arg == "--host-build-digest") {
            auto [host, digest] = parse_assignment(value(arg), arg);
            if (!valid_host(host))
                throw std::invalid_argument("unknown evidence host '" + host + "'");
            if (!valid_digest(digest))
                throw std::invalid_argument(
                    "--host-build-digest must be lowercase SHA-256");
            if (!options.build_digests.emplace(std::move(host), std::move(digest)).second)
                throw std::invalid_argument("duplicate --host-build-digest host");
        } else if (arg == "--require-hosts") {
            const auto hosts = split_hosts(value(arg));
            if (hosts.empty())
                throw std::invalid_argument(
                    "--require-hosts requires at least one valid host");
            for (const auto& host : hosts) {
                if (!valid_host(host))
                    throw std::invalid_argument("unknown evidence host '" + host + "'");
                if (seen_required_hosts.insert(host).second)
                    options.required_hosts.push_back(host);
            }
        } else if (arg == "--format") {
            if (seen_format)
                throw std::invalid_argument("duplicate --format");
            seen_format = true;
            options.format = value(arg);
        } else {
            throw std::invalid_argument("unknown verify option '" + std::string(arg) + "'");
        }
    }
    if (options.format != "text" && options.format != "json")
        throw std::invalid_argument("--format must be text or json");
    if (options.fixtures.empty())
        throw std::runtime_error(
            "cannot locate installed Settings fixtures; use --fixtures or KOVA_UI_FIXTURES");
    if (!options.record_cases.empty() && options.record_hosts.empty())
        throw std::invalid_argument("--record-case requires --record-host");
    for (const auto& [host, digest] : options.build_digests) {
        (void)digest;
        if (options.binaries.contains(host))
            throw std::invalid_argument(
                "--host-build-digest conflicts with --host-binary for " + host);
    }
    for (const auto& [host, path] : options.result_files) {
        (void)path;
        if (std::ranges::find(options.record_hosts, host) ==
            options.record_hosts.end())
            throw std::invalid_argument(
                "--case-results host is not selected by --record-host: " + host);
    }
    for (const auto& host : options.record_hosts)
        if (!options.result_files.contains(host))
            throw std::invalid_argument(
                "--record-host requires --case-results for " + host);
    return options;
}

} // namespace

int run_verify(const Arguments& args, const fs::path& executable) {
    if (args.size() == 1 && (args[0] == "--help" || args[0] == "-h")) {
        std::cout << kUsage;
        return 0;
    }
    const bool json = requested_json(args);
    Report report;
    report.evidence = requested_evidence(args).value_or(default_evidence_path());
    try {
        const auto options = parse_options(args, executable);
        report.evidence = options.evidence;
        report.required_hosts = options.required_hosts;
        report.coverage = !options.required_hosts.empty()
            ? "publication"
            : options.record_hosts.empty() ? "none" : "partial";

        auto suite = conformance::verify_settings_suite(options.fixtures);
        report.suite = suite;
        for (const auto& case_id : options.record_cases)
            if (std::ranges::find(suite.cases, case_id,
                                  &conformance::SettingsCase::id) == suite.cases.end())
                throw std::runtime_error("unknown Settings case '" + case_id + "'");

        std::vector<EvidenceRecord> records;
        if (fs::exists(options.evidence))
            records = conformance::read_evidence_file(options.evidence);
        report.present = !records.empty();
        report.records = records.size();

        std::map<std::string, std::string, std::less<>> expected_builds;
        auto resolve_builds = [&](const std::vector<std::string>& hosts,
                                  bool required) {
            for (const auto& host : hosts) {
                const auto digest = host_digest(host, options.binaries,
                                                options.build_digests, suite);
                if (digest.empty()) {
                    if (required)
                        report.errors.push_back(
                            "missing host build credentials for publication: " + host);
                    else
                        throw std::runtime_error(
                            "missing host build credentials for --record-host " + host);
                } else {
                    expected_builds.emplace(host, digest);
                }
            }
        };
        resolve_builds(options.required_hosts, true);
        resolve_builds(options.record_hosts, false);

        std::map<std::string, CaseResults, std::less<>> results_by_host;
        for (const auto& [host, path] : options.result_files) {
            auto results = conformance::read_case_results_file(path);
            if (results.host != host)
                throw std::runtime_error(
                    "case result host mismatch for " + path.string());
            const auto result_errors =
                conformance::validate_case_results(results, suite);
            report.errors.insert(report.errors.end(), result_errors.begin(),
                                 result_errors.end());
            results_by_host.emplace(host, std::move(results));
        }

        std::vector<EvidenceRecord> changed;
        for (const auto& host : options.record_hosts) {
            const auto found = results_by_host.find(host);
            if (found == results_by_host.end())
                throw std::runtime_error("missing executed case results for " + host);
            const auto digest = expected_builds.find(host);
            if (digest == expected_builds.end())
                throw std::runtime_error("missing resolved build digest for " + host);
            for (const auto& result : found->second.cases) {
                if (!options.record_cases.empty() &&
                    std::ranges::find(options.record_cases, result.case_id) ==
                        options.record_cases.end())
                    continue;
                std::erase_if(records, [&](const auto& record) {
                    return record.host == host && record.case_id == result.case_id;
                });
                auto record = conformance::make_evidence_record(
                    host, result.case_id, result.status, result.approval,
                    digest->second, suite, result.mount_ops, result.relayout_nodes);
                changed.push_back(record);
                records.push_back(std::move(record));
            }
            report.recorded_hosts.push_back(host);
        }
        for (const auto& case_id : options.record_cases) {
            const bool executed = std::ranges::any_of(changed, [&](const auto& record) {
                return record.case_id == case_id;
            });
            if (!executed)
                report.errors.push_back(
                    "Settings case was not executed: " + case_id);
        }
        std::ranges::sort(records, [](const auto& left, const auto& right) {
            if (left.host != right.host) return left.host < right.host;
            return left.case_id < right.case_id;
        });

        if (!options.required_hosts.empty()) {
            auto validation = conformance::validate_evidence(
                records, suite, expected_builds, options.required_hosts);
            report.errors.insert(report.errors.end(), validation.errors.begin(),
                                 validation.errors.end());
        } else if (!changed.empty()) {
            auto validation = conformance::validate_evidence(
                changed, suite, expected_builds, {});
            report.errors.insert(report.errors.end(), validation.errors.begin(),
                                 validation.errors.end());
        } else if (!records.empty()) {
            auto validation = conformance::validate_evidence(
                records, suite, expected_builds, {});
            report.errors.insert(report.errors.end(), validation.errors.begin(),
                                 validation.errors.end());
        }
        if (!report.errors.empty()) {
            print_failure(report, json);
            return 1;
        }
        if (!options.record_hosts.empty())
            write_evidence_store(options.evidence, records);
        report.present = !records.empty();
        report.records = records.size();
        print_success(report, json, !options.record_hosts.empty());
        return 0;
    } catch (const std::invalid_argument& error) {
        report.errors = {error.what()};
        print_failure(report, json);
        return 2;
    } catch (const std::exception& error) {
        report.errors = {error.what()};
        print_failure(report, json);
        return 1;
    }
}

} // namespace kova::ui_tool
