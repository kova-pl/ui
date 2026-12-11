#include "kova_client.hpp"

#include "kova/sema/json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <source_location>
#include <string>
#include <string_view>

namespace {

namespace fs = std::filesystem;
using kova::sema::JsonReader;
using kova::ui_tool::run_process;

#ifndef KOVA_UI_SOURCE_ROOT
#define KOVA_UI_SOURCE_ROOT "."
#endif

void check(bool condition, const std::source_location location = std::source_location::current()) {
    if (condition) return;
    std::cerr << location.file_name() << ':' << location.line() << ": check failed\n";
    std::exit(EXIT_FAILURE);
}

class TempDirectory {
public:
    TempDirectory() {
        std::random_device random;
        for (int attempt = 0; attempt < 32; ++attempt) {
            path = fs::temp_directory_path() /
                ("kova-ui-fmt-lint-" + std::to_string(random()) + "-" + std::to_string(attempt));
            std::error_code error;
            if (fs::create_directory(path, error)) return;
        }
        throw std::runtime_error("could not create UI fmt/lint fixture directory");
    }

    ~TempDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    fs::path write(const std::string& name, std::string_view contents) const {
        const auto file = path / name;
        std::ofstream output(file, std::ios::binary | std::ios::trunc);
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        output.close();
        check(static_cast<bool>(output), std::source_location::current());
        return file;
    }

    static std::string read(const fs::path& file) {
        std::ifstream input(file, std::ios::binary);
        check(static_cast<bool>(input), std::source_location::current());
        std::string contents{std::istreambuf_iterator<char>(input),
                             std::istreambuf_iterator<char>()};
        return contents;
    }

    fs::path path;
};

void test_ui_handler_lint(const fs::path& compiler, const fs::path& tool,
                          const TempDirectory& fixture) {
    constexpr std::string_view source = R"(
struct PanelProps { on_click: fn() -> bool }
)";
    const auto file = fixture.write("handlers.kova", source);
    const auto core = run_process(compiler, {"lint", "--format=json", file.string()});
    check(core.status == 0);
    const auto core_report = JsonReader(core.out).read();
    for (const auto& warning : core_report.at("warnings").items()) {
        check(!warning.at("code").text().starts_with("W122"));
    }

    const auto ui = run_process(tool, {"lint", "--format=json", file.string()});
    check(ui.status == 0);
    const auto ui_report = JsonReader(ui.out).read();
    const auto& warnings = ui_report.at("warnings").items();
    const auto warning = std::ranges::find_if(warnings, [](const auto& item) {
        return item.at("code").text() == "W1222";
    });
    check(warning != warnings.end());
    check(warning->at("offset").number<std::size_t>() == source.find("on_click"));
    check(warning->at("length").number<std::size_t>() == std::string_view("on_click").size());
}

std::size_t position_of(const std::string& source, std::string_view needle);

std::optional<kova::sema::Json> diagnostic(const kova::sema::Json& report, std::string_view section,
                                           std::string_view code) {
    for (const auto& item : report.at(section).items()) {
        if (item.at("code").text() == code) return item;
    }
    return std::nullopt;
}

std::size_t diagnostic_count(const kova::sema::Json& report, std::string_view section,
                             std::string_view code) {
    return static_cast<std::size_t>(std::ranges::count_if(
        report.at(section).items(), [&](const auto& item) { return item.at("code").text() == code; }));
}

void test_agent_lint_spans(const fs::path& tool, const TempDirectory& fixture) {
    constexpr std::string_view source = R"(
package fixture.agent_lints

import x.ui

struct ButtonProps {
    label: String = "",
    on_click: Option[fn() -> void] = None,
}

fn Button(props: ButtonProps) -> UiNode {
    return Container(ContainerProps { children: UiChildren.from_slice([]) })
}

struct PanelController {}

impl PanelController {
    pub fn save(self) {}
}

struct OtherController {}

impl OtherController {
    pub fn missing(self) {}
}

struct PanelAgentSpec {
    actions: [2]String,
    closed: bool = false,
    domain: Option[i64] = None,
    items: Option[fn() -> i64] = None,
}

fn missing() {}

@x.ui.view
fn panel() -> UiNode {
    let _unnamed = Button(ButtonProps { on_click: None })
    let _first = Button(ButtonProps { label: "Delete", on_click: None })
    let _second = Button(ButtonProps { label: "delete", on_click: None })
    let _spec = PanelAgentSpec { actions: ["save", "missing"], closed: true }
    return Column(ColumnProps { children: UiChildren.from_slice([]) })
}

fn main() {
    let _ = panel()
}
)";
    const auto file = fixture.write("agent_lints.kova", source);
    const auto result = run_process(tool, {"lint", "--format=json", file.string()});
    check(result.status == 0, std::source_location::current());
    const auto report = JsonReader(result.out).read();

    const auto unnamed = diagnostic(report, "warnings", "W1225");
    check(unnamed.has_value(), std::source_location::current());
    const auto button = std::string_view(source).find("let _unnamed = Button(") +
        std::string_view("let _unnamed = ").size();
    check(unnamed->at("offset").number<std::size_t>() == button);
    check(unnamed->at("length").number<std::size_t>() == std::string_view("Button").size());

    const auto delete_at = position_of(std::string(source), "\"Delete\"");
    const auto delete_lower_at = position_of(std::string(source), "\"delete\"");
    check(diagnostic_count(report, "warnings", "W1226") == 2);
    check(std::ranges::any_of(report.at("warnings").items(), [&](const auto& item) {
        return item.at("code").text() == "W1226" &&
            item.at("offset").template number<std::size_t>() == delete_at &&
            item.at("length").template number<std::size_t>() == std::string_view("\"Delete\"").size();
    }));
    check(std::ranges::any_of(report.at("warnings").items(), [&](const auto& item) {
        return item.at("code").text() == "W1226" &&
            item.at("offset").template number<std::size_t>() == delete_lower_at &&
            item.at("length").template number<std::size_t>() == std::string_view("\"delete\"").size();
    }));

    const auto missing_at = position_of(std::string(source), "\"missing\"");
    const auto closed_at = position_of(std::string(source), "closed: true");
    check(diagnostic_count(report, "warnings", "W1227") == 2);
    check(std::ranges::any_of(report.at("warnings").items(), [&](const auto& item) {
        return item.at("code").text() == "W1227" &&
            item.at("offset").template number<std::size_t>() == missing_at &&
            item.at("length").template number<std::size_t>() == std::string_view("\"missing\"").size();
    }));
    check(std::ranges::any_of(report.at("warnings").items(), [&](const auto& item) {
        return item.at("code").text() == "W1227" &&
            item.at("offset").template number<std::size_t>() == closed_at &&
            item.at("length").template number<std::size_t>() == std::string_view("closed").size();
    }));
}

void test_sensitive_error_is_non_waivable(const fs::path& tool, const TempDirectory& fixture) {
    constexpr std::string_view source = R"(
package fixture.sensitive

import x.ui

@annotation(targets: [.struct, .field])
struct sensitive {}

enum AgentPolicy {
    Allow,
    Secret,
    Hidden,
}

pub struct Credential {
    @sensitive
    pub secret: String,
}

struct InputProps {
    value: String,
    agent: AgentPolicy = AgentPolicy.Secret,
}

fn Input(props: InputProps) -> UiNode {
    return Container(ContainerProps { children: UiChildren.from_slice([]) })
}

@allow(E_UI_SENSITIVE_EXPOSED, reason: "this acknowledgement must not suppress a safety error")
@x.ui.view
fn login(credential: Credential) -> UiNode {
    let exposed = credential.secret
    let forwarded = exposed
    return Input(InputProps {
        value: forwarded,
        agent: AgentPolicy.Allow,
    })
}
)";
    const auto file = fixture.write("sensitive.kova", source);
    const auto baseline = fixture.write("kova.baseline.json", R"({
  "schema_version": 1,
  "entries": [
    {
      "id": "b2sensitive",
      "rule": "ui-sensitive-exposed",
      "file": "sensitive.kova",
      "symbol": "login",
      "status": "confirmed_ok",
      "reason": "attempted suppression",
      "confirmed_at": "2026-11-28"
    },
    {
      "id": "b2sensitivecode",
      "rule": "E_UI_SENSITIVE_EXPOSED",
      "file": "sensitive.kova",
      "symbol": "login",
      "status": "confirmed_ok",
      "reason": "attempted suppression",
      "confirmed_at": "2026-11-28"
    }
  ]
}
)");
    const auto result = run_process(tool,
        {"lint", "--format=json", "--baseline", baseline.string(), file.string()});
    check(result.status == 1, std::source_location::current());
    const auto report = JsonReader(result.out).read();
    const auto error = diagnostic(report, "errors", "E_UI_SENSITIVE_EXPOSED");
    check(error.has_value(), std::source_location::current());
    check(error->at("severity").text() == "error");
    check(error->at("ack_status").text() == "unwaivable");
    check(report.at("clean").flag() == false);

    const auto policy = position_of(std::string(source), "AgentPolicy.Allow");
    check(error->at("offset").number<std::size_t>() == policy);
    check(error->at("length").number<std::size_t>() ==
          std::string_view("AgentPolicy.Allow").size());
}

void test_accessibility_name_satisfies_w1225(const fs::path& tool,
                                             const TempDirectory& fixture) {
    constexpr std::string_view source = R"(
package fixture.accessibility

import x.ui

@x.ui.view
fn panel(value: Rx[String]) -> UiNode {
    return Input(InputProps {
        value: value,
        web: Some(WebProps { aria_label: "Account name", test_id: "account-name" }),
    })
}
)";
    const auto file = fixture.write("accessibility.kova", source);
    const auto result = run_process(tool, {"lint", "--format=json", file.string()});
    check(result.status == 0, std::source_location::current());
    const auto report = JsonReader(result.out).read();
    check(diagnostic_count(report, "warnings", "W1225") == 0,
          std::source_location::current());
}

void test_hidden_controls_do_not_compete_for_w1226(const fs::path& tool,
                                                   const TempDirectory& fixture) {
    constexpr std::string_view source = R"(
package fixture.hidden_labels

import x.ui

enum AgentPolicy {
    Allow,
    Secret,
    Hidden,
}

struct ButtonProps {
    label: String = "",
    agent: AgentPolicy = AgentPolicy.Allow,
    on_click: Option[fn() -> void] = None,
}

fn Button(props: ButtonProps) -> UiNode {
    return Container(ContainerProps { children: UiChildren.from_slice([]) })
}

struct GroupProps {
    agent: AgentPolicy = AgentPolicy.Allow,
    children: UiChildren,
}

fn Group(props: GroupProps) -> UiNode {
    return Container(ContainerProps { children: props.children })
}

@x.ui.view
fn panel() -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([
            Button(ButtonProps { label: "Archive", on_click: None }),
            Button(ButtonProps {
                label: "Archive",
                agent: AgentPolicy.Hidden,
                on_click: None,
            }),
            Group(GroupProps {
                agent: AgentPolicy.Hidden,
                children: UiChildren.from_slice([
                    Button(ButtonProps { label: "Archive", on_click: None }),
                ]),
            }),
        ]),
    })
}
)";
    const auto file = fixture.write("hidden_labels.kova", source);
    const auto result = run_process(tool, {"lint", "--format=json", file.string()});
    check(result.status == 0, std::source_location::current());
    const auto report = JsonReader(result.out).read();
    check(diagnostic_count(report, "warnings", "W1226") == 0,
          std::source_location::current());
}

void test_w1226_requires_literal_or_constant_label(const fs::path& tool,
                                                   const TempDirectory& fixture) {
    constexpr std::string_view source = R"(
package fixture.static_labels

import x.ui

const ARCHIVE_LABEL: String = "Archive"

struct ButtonProps {
    label: String = "",
    on_click: Option[fn() -> void] = None,
}

fn Button(props: ButtonProps) -> UiNode {
    return Container(ContainerProps { children: UiChildren.from_slice([]) })
}

fn delete_label(text: String) -> String {
    return text
}

fn remove_label(text: String) -> String {
    return text
}

@x.ui.view
fn panel() -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([
            Button(ButtonProps { label: delete_label("Delete"), on_click: None }),
            Button(ButtonProps { label: remove_label("Delete"), on_click: None }),
            Button(ButtonProps { label: ARCHIVE_LABEL, on_click: None }),
            Button(ButtonProps { label: ARCHIVE_LABEL, on_click: None }),
        ]),
    })
}
)";
    const auto file = fixture.write("static_labels.kova", source);
    const auto result = run_process(tool, {"lint", "--format=json", file.string()});
    check(result.status == 0, std::source_location::current());
    const auto report = JsonReader(result.out).read();
    check(diagnostic_count(report, "warnings", "W1226") == 2,
          std::source_location::current());

    const auto text = std::string(source);
    const auto view = position_of(text, "@x.ui.view");
    const auto first = text.find("ARCHIVE_LABEL", view);
    const auto second = text.find("ARCHIVE_LABEL", first + 1);
    check(first != std::string::npos && second != std::string::npos,
          std::source_location::current());
    for (const auto expected : {first, second}) {
        check(std::ranges::any_of(report.at("warnings").items(), [&](const auto& item) {
            return item.at("code").text() == "W1226" &&
                item.at("offset").template number<std::size_t>() == expected &&
                item.at("length").template number<std::size_t>() ==
                    std::string_view("ARCHIVE_LABEL").size();
        }), std::source_location::current());
    }
    const auto helper_argument = position_of(text, "\"Delete\"");
    check(std::ranges::none_of(report.at("warnings").items(), [&](const auto& item) {
        return item.at("code").text() == "W1226" &&
            item.at("offset").template number<std::size_t>() == helper_argument;
    }), std::source_location::current());
}

void test_native_layout_lints(const fs::path& tool, const TempDirectory& fixture) {
    const std::string source = R"(
package fixture.native_layout

import x.ui

struct ButtonProps { label: String, style: Style }
fn Button(props: ButtonProps) -> UiNode { return Canvas(CanvasProps { style: props.style }) }
fn activate() {}

struct BadgeProps { bg: u32 }
fn Badge(props: BadgeProps) -> UiNode { return Canvas(CanvasProps {}) }

@x.ui.view
fn panel(dynamic_width: i32) -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([
            Button(ButtonProps { label: "Tiny", style: Style { width: 2_4, height: 38 } }),
            Button(ButtonProps { label: "Large", style: Style { width: 44, height: 52 } }),
            Button(ButtonProps { label: "Constrained", style: Style { max_width: 30 } }),
            Button(ButtonProps { label: "Clamped", style: Style { width: 21, min_width: 44 } }),
            Button(ButtonProps { label: "Dynamic", style: Style { width: dynamic_width } }),
            Canvas(CanvasProps { style: Style { width: 13, height: 11 } }),
            Canvas(CanvasProps { on_click: Some(activate) }),
            Text(TextProps { text: Rx.const("Activate"), role: Role.Button, on_click: Some(activate) }),
            Badge(BadgeProps { bg: 0x123456ff }),
        ]),
    })
}
)";
    const auto file = fixture.write("native_layout.kova", source);
    const auto base = run_process(tool, {"lint", "--format=json", file.string()});
    check(base.status == 0);
    const auto normal = JsonReader(base.out).read();
    check(diagnostic_count(normal, "warnings", "W1228") == 2);
    check(diagnostic_count(normal, "warnings", "W1229") == 0);

    const auto strict = run_process(tool, {"lint", "--format=json", "--deny-warnings", "--no-tells", file.string()});
    check(strict.status == 1);
    const auto report = JsonReader(strict.out).read();
    check(diagnostic_count(report, "warnings", "W1228") == 2);
    check(diagnostic_count(report, "warnings", "W1229") == 7);
    const auto span = [&](std::string_view code, std::string_view rule, size_t offset, size_t length) {
        check(std::ranges::any_of(report.at("warnings").items(), [&](const auto& item) {
            return item.at("code").text() == code && item.at("rule").text() == rule &&
                item.at("offset").template number<size_t>() == offset &&
                item.at("length").template number<size_t>() == length &&
                item.at("line").template number<size_t>().value_or(0) > 0 &&
                item.at("end_col").template number<size_t>().value_or(0) ==
                    item.at("col").template number<size_t>().value_or(0) + length;
        }));
    };
    span("W1228", "ui-mobile-touch-target", position_of(source, "2_4"), 3);
    span("W1228", "ui-mobile-touch-target", position_of(source, "max_width: 30") + 11, 2);
    span("W1229", "ui-hardcoded-tell", position_of(source, "0x123456ff"), 10);
    span("W1229", "ui-hardcoded-tell", position_of(source, "CanvasProps { on_click"), 11);
}

void test_standalone_agent_spec_is_linted(const fs::path& tool,
                                          const TempDirectory& fixture) {
    constexpr std::string_view source = R"(
package fixture.standalone

struct SettingsController {}

impl SettingsController {
    pub fn save(self) {}
}

struct OtherController {}

impl OtherController {
    pub fn missing(self) {}
}

struct SettingsAgentSpec {
    actions: [2]String,
    closed: bool = false,
}

fn missing() {}

fn spec() -> SettingsAgentSpec {
    return SettingsAgentSpec { actions: ["save", "missing"], closed: false }
}
)";
    check(std::string_view(source).find("view") == std::string_view::npos);
    check(std::string_view(source).find("Props") == std::string_view::npos);
    const auto file = fixture.write("standalone_spec.kova", source);
    const auto result = run_process(tool, {"lint", "--format=json", file.string()});
    check(result.status == 0, std::source_location::current());
    const auto report = JsonReader(result.out).read();
    check(diagnostic_count(report, "warnings", "W1227") == 1,
          std::source_location::current());
    const auto invalid = diagnostic(report, "warnings", "W1227");
    check(invalid.has_value(), std::source_location::current());
    check(invalid->at("offset").number<std::size_t>() ==
          position_of(std::string(source), "\"missing\""),
          std::source_location::current());
    check(invalid->at("length").number<std::size_t>() ==
          std::string_view("\"missing\"").size(), std::source_location::current());
    check(std::ranges::none_of(report.at("warnings").items(), [&](const auto& item) {
        return item.at("code").text() == "W1227" &&
            item.at("offset").template number<std::size_t>() ==
                position_of(std::string(source), "\"save\"");
    }), std::source_location::current());
}

// Deliberately pessimistic bound for the vocabulary's 3,500-token budget.
// Whitespace alone undercounts BPE tokens, so split snake_case, camelCase,
// digit boundaries, and punctuation, then charge every subword at least one
// token per two bytes. Non-ASCII bytes are charged individually.
std::size_t subword_token_bound(std::string_view text) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size();) {
        const auto ch = static_cast<unsigned char>(text[i]);
        if (std::isspace(ch)) {
            ++i;
            continue;
        }
        if (!std::isalnum(ch)) {
            ++count;
            ++i;
            continue;
        }
        auto end = i;
        while (end < text.size() &&
               (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_'))
            ++end;
        for (auto first = i; first < end;) {
            if (text[first] == '_') {
                ++first;
                continue;
            }
            auto current = first + 1;
            while (current < end && text[current] != '_') {
                const auto previous = static_cast<unsigned char>(text[current - 1]);
                const auto next = static_cast<unsigned char>(text[current]);
                const auto after = current + 1 < end
                    ? static_cast<unsigned char>(text[current + 1]) : 0;
                if ((std::islower(previous) && std::isupper(next)) ||
                    (std::isdigit(previous) != std::isdigit(next)) ||
                    (std::isupper(previous) && std::isupper(next) && std::islower(after)))
                    break;
                ++current;
            }
            count += (current - first + 1) / 2;
            first = current;
        }
        i = end;
    }
    return count;
}

std::set<std::string> public_node_controls(std::string_view source) {
    std::set<std::string> controls;
    for (std::size_t position = 0;
         (position = source.find("pub fn ", position)) != std::string_view::npos;) {
        if (position > 0 && source[position - 1] != '\n') {
            position += 7;
            continue;
        }
        const auto line_end = source.find('\n', position);
        const auto line = source.substr(position, line_end - position);
        position += 7;
        if (line.find("-> UiNode") == std::string_view::npos) continue;
        auto name_end = position;
        while (name_end < source.size() &&
               (std::isalnum(static_cast<unsigned char>(source[name_end])) ||
                source[name_end] == '_'))
            ++name_end;
        if (name_end > position) controls.emplace(source.substr(position, name_end - position));
    }
    return controls;
}

std::set<std::string> enum_variants(std::string_view source, std::string_view name) {
    std::set<std::string> variants;
    const auto marker = "pub enum " + std::string(name);
    const auto begin = source.find(marker);
    check(begin != std::string_view::npos, std::source_location::current());
    const auto open = source.find('{', begin);
    const auto close = source.find('}', open);
    check(open != std::string_view::npos && close != std::string_view::npos);
    auto body = source.substr(open + 1, close - open - 1);
    for (std::size_t position = 0; position < body.size();) {
        const auto comma = body.find(',', position);
        auto item = body.substr(position, comma == std::string_view::npos
            ? body.size() - position : comma - position);
        const auto comment = item.find("//");
        if (comment != std::string_view::npos) item = item.substr(0, comment);
        while (!item.empty() && std::isspace(static_cast<unsigned char>(item.front())))
            item.remove_prefix(1);
        auto end = item.find_first_of(" ({<\n");
        if (end == std::string_view::npos) end = item.size();
        if (end > 0) variants.emplace(item.substr(0, end));
        if (comma == std::string_view::npos) break;
        position = comma + 1;
    }
    return variants;
}

void test_vocab(const fs::path& tool) {
    const auto first = run_process(tool, {"vocab"});
    const auto second = run_process(tool, {"vocab"});
    check(first.status == 0 && second.status == 0, std::source_location::current());
    check(first.out == second.out);
    check(subword_token_bound(first.out) <= 3500, std::source_location::current());
    check(first.out.find("AgentPolicy") != std::string::npos);
    check(first.out.find("set_value") != std::string::npos);
    check(first.out.find("restore") != std::string::npos);
    check(first.out.find("E_UI_SENSITIVE_EXPOSED") != std::string::npos);
    check(first.out.find("non-waivable") != std::string::npos);

    const fs::path root = KOVA_UI_SOURCE_ROOT;
    const auto ui_source = TempDirectory::read(root / "x/ui/ui.kova") +
        TempDirectory::read(root / "x/ui/base.kova") +
        TempDirectory::read(root / "x/ui/shader.kova");
    const auto controls = public_node_controls(ui_source);
    check(!controls.empty());
    for (const auto& control : controls)
        check(first.out.find(control + "(") != std::string::npos,
              std::source_location::current());

    const auto style = TempDirectory::read(root / "x/ui/style.kova");
    for (const auto name : {"Role", "ColorToken", "FontToken", "ShadowToken", "FlexDir",
                            "Align", "Justify", "Overflow"}) {
        const auto variants = enum_variants(style, name);
        check(!variants.empty());
        for (const auto& variant : variants)
            check(first.out.find(variant) != std::string::npos,
                  std::source_location::current());
    }

    const auto actions = TempDirectory::read(
        root / "conformance/fixtures/settings_page.agent.v1.json");
    std::set<std::string> action_names;
    for (std::size_t position = 0;
         (position = actions.find("\"name\": \"", position)) != std::string::npos;) {
        position += std::string_view("\"name\": \"").size();
        const auto end = actions.find('"', position);
        check(end != std::string::npos);
        action_names.insert(actions.substr(position, end - position));
        position = end + 1;
    }
    check(!action_names.empty());
    for (const auto& action : action_names)
        check(first.out.find(action) != std::string::npos, std::source_location::current());

    const auto json = run_process(tool, {"vocab", "--format=json"});
    check(json.status == 0);
    check(JsonReader(json.out).read().at("vocab").text() == first.out);
}

std::size_t position_of(const std::string& source, std::string_view needle) {
    const auto position = source.find(needle);
    check(position != std::string::npos);
    return position;
}

void test_formatter_canonical_order(const fs::path& tool, const TempDirectory& fixture) {
    const auto file = fixture.write("format.kova", R"(
@x.ui.view
fn panel() -> UiNode {
    let children = UiChildren.from_slice([child])
    return Column(ColumnProps {
        children: children,
        on_click: || refresh(),
        macos: macos_opts,
        style: Style { padding: padding, flex: 1.0 },
        text: "title",
    })
}
)");
    const auto first = run_process(tool, {"fmt", file.string()}, fixture.path.string());
    check(first.status == 0, std::source_location::current());
    const auto formatted = TempDirectory::read(file);
    const auto text_at = position_of(formatted, "text:");
    const auto style_at = position_of(formatted, "style:");
    const auto macos_at = position_of(formatted, "macos:");
    const auto click_at = position_of(formatted, "on_click:");
    const auto children_at = position_of(formatted, "children:");
    check(text_at < style_at);
    check(style_at < macos_at);
    check(macos_at < click_at);
    check(click_at < children_at);

    const auto second = run_process(tool, {"fmt", file.string()}, fixture.path.string());
    check(second.status == 0, std::source_location::current());
    check(TempDirectory::read(file) == formatted);
}

void test_formatter_nested_order(const fs::path& tool, const TempDirectory& fixture) {
    const auto file = fixture.write("nested.kova", R"(
@x.ui.view
fn panel() -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([Text(TextProps {
            children: [],
            text: "hi",
            style: Style { flex: 1.0 },
        })]),
        style: Style { flex: 1.0 },
    })
}
)");
    const auto result = run_process(tool, {"fmt", file.string()}, fixture.path.string());
    check(result.status == 0, std::source_location::current());
    const auto formatted = TempDirectory::read(file);
    const auto inner = formatted.find("text: \"hi\"");
    check(inner != std::string::npos);
    check(formatted.find("style:", inner) != std::string::npos);
    check(formatted.find("children:", inner) > formatted.find("style:", inner));
}

void test_formatter_preserves_effectful_children(const fs::path& tool, const TempDirectory& fixture) {
    const auto file = fixture.write("effectful.kova", R"(
fn panel(child: UiNode) -> UiNode {
    let mut gap = 0
    let first = Row(RowProps {
        children: UiChildren.from_slice([if true { gap += 1; child } else { child }]),
        gap: gap,
    })
    return Row(RowProps {
        children: UiChildren.from_slice([update_gap(child)]),
        gap: gap,
    })
}
)");
    const auto result = run_process(tool, {"fmt", file.string()}, fixture.path.string());
    check(result.status == 0);
    const auto formatted = TempDirectory::read(file);
    const auto second = formatted.find("return Row");
    check(second != std::string::npos);
    for (const auto part : {formatted.substr(0, second), formatted.substr(second)})
        check(position_of(part, "children:") < position_of(part, "gap:"));
}

void test_formatter_spread_is_anchored(const fs::path& tool,
                                       const TempDirectory& fixture) {
    const auto source = R"(
@x.ui.view
fn panel(base: ColumnProps) -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([]),
        ..base,
        style: Style { flex: 1.0 },
    })
}
)";
    const auto file = fixture.write("spread.kova", source);
    const auto result = run_process(tool, {"fmt", file.string()}, fixture.path.string());
    check(result.status == 0, std::source_location::current());
    const auto formatted = TempDirectory::read(file);
    const auto children_at = position_of(formatted, "children:");
    const auto spread_at = position_of(formatted, "..base");
    const auto style_at = position_of(formatted, "style:");
    check(children_at < spread_at);
    check(spread_at < style_at);

    const auto second = run_process(tool, {"fmt", file.string()}, fixture.path.string());
    check(second.status == 0, std::source_location::current());
    check(TempDirectory::read(file) == formatted);
}

void test_formatter_comments_disable_reorder(const fs::path& tool,
                                             const TempDirectory& fixture) {
    const auto file = fixture.write("comment.kova", R"(
@x.ui.view
fn panel() -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([]),
        // keep this annotation attached
        style: Style { flex: 1.0 },
    })
}
)");
    const auto result = run_process(tool, {"fmt", file.string()}, fixture.path.string());
    check(result.status == 0, std::source_location::current());
    const auto formatted = TempDirectory::read(file);
    check(position_of(formatted, "children:") < position_of(formatted, "style:"));
}

}  // namespace

int main(int argc, char** argv) {
    check(argc == 3);
    std::error_code error;
    fs::current_path(KOVA_UI_SOURCE_ROOT, error);
    check(!error);
    const fs::path compiler = fs::absolute(argv[1]);
    const fs::path tool = fs::absolute(argv[2]);
    TempDirectory fixture;

    test_ui_handler_lint(compiler, tool, fixture);
    test_agent_lint_spans(tool, fixture);
    test_sensitive_error_is_non_waivable(tool, fixture);
    test_accessibility_name_satisfies_w1225(tool, fixture);
    test_hidden_controls_do_not_compete_for_w1226(tool, fixture);
    test_w1226_requires_literal_or_constant_label(tool, fixture);
    test_standalone_agent_spec_is_linted(tool, fixture);
    test_native_layout_lints(tool, fixture);
    test_vocab(tool);
    test_formatter_canonical_order(tool, fixture);
    test_formatter_nested_order(tool, fixture);
    test_formatter_preserves_effectful_children(tool, fixture);
    test_formatter_spread_is_anchored(tool, fixture);
    test_formatter_comments_disable_reorder(tool, fixture);
    std::cout << "ui fmt/lint tests passed\n";
    return 0;
}
