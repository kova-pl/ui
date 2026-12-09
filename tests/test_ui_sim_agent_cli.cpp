#include "ui_sim.hpp"

#include "kova/common/json.hpp"
#include "kova/view_backend/agent_schema.hpp"
#include "kova/view_backend/view_hir.hpp"

#include <cstdlib>
#include <iostream>
#include <sstream>
#include <source_location>
#include <string>
#include <vector>

namespace {

using namespace kova::view_backend;
using kova::common::Json;
using kova::common::JsonReader;
using kova::ui_tool::Arguments;
using kova::ui_tool::ScratchDirectory;
using kova::ui_tool::write_file;

void check(bool condition, std::string_view message = "check failed",
           std::source_location at = std::source_location::current()) {
    if (condition) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << message << '\n';
    std::exit(EXIT_FAILURE);
}

ViewHirUnit make_view() {
    ViewHirUnit unit;
    unit.view_id = 501;
    ViewNode node;
    node.structural_slot_id = 1;
    node.primitive = PrimitiveKind::Input;
    unit.templates = {{0, {node}}};

    AgentNodeDescriptor descriptor;
    descriptor.template_id = 0;
    descriptor.structural_slot_id = 1;
    descriptor.component_kind = "input";
    descriptor.label = "Name";
    descriptor.section_chain = {"General"};
    descriptor.value_domain = {.kind = AgentDomainKind::Text};
    descriptor.policy_kind = AgentPolicy::Allow;
    descriptor.origin = AgentValueOrigin::Public;
    unit.callback_imports.push_back({1, 1, CallbackRole::AgentActionEntry, true, "set_value"});
    descriptor.actions.push_back({"set_value", 0, {CodecId::GermanString24}});
    unit.agent_descriptors.push_back(std::move(descriptor));
    return unit;
}

struct CliResult {
    int status = 0;
    std::vector<std::string> lines;
};

CliResult run(std::vector<std::string> args) {
    CliResult result;
    std::ostringstream captured;
    auto* previous = std::cout.rdbuf(captured.rdbuf());
    result.status = kova::ui_tool::run_sim(Arguments(std::move(args)));
    std::cout.rdbuf(previous);
    std::istringstream lines(captured.str());
    for (std::string line; std::getline(lines, line);) result.lines.push_back(std::move(line));
    return result;
}

std::optional<Json> entry_with_label(const Json& snapshot, std::string_view label) {
    for (const auto& entry : snapshot.items())
        if (entry.at("label").text() == label) return entry;
    return std::nullopt;
}

std::string pretty_json(std::string_view compact) {
    std::string out;
    size_t indent = 0;
    bool in_string = false;
    bool escaped = false;
    for (const char ch : compact) {
        if (in_string) {
            out += ch;
            if (escaped) escaped = false;
            else if (ch == '\\') escaped = true;
            else if (ch == '"') in_string = false;
            continue;
        }
        if (ch == '"') {
            in_string = true;
            out += ch;
        } else if (ch == '{' || ch == '[') {
            out += ch;
            out += '\n';
            out.append(++indent * 2, ' ');
        } else if (ch == '}' || ch == ']') {
            out += '\n';
            out.append(--indent * 2, ' ');
            out += ch;
        } else if (ch == ',') {
            out += ch;
            out += '\n';
            out.append(indent * 2, ' ');
        } else if (ch == ':') {
            out += ": ";
        } else {
            out += ch;
        }
    }
    out += '\n';
    return out;
}

void write_view_pair(const ScratchDirectory& directory, std::string_view view_bytes,
                     std::string_view sidecar_bytes,
                     std::filesystem::path& view, std::filesystem::path& manifest) {
    view = directory.path() / "view.json";
    manifest = directory.path() / "sidecar.json";
    write_file(view, view_bytes);
    write_file(manifest, sidecar_bytes);
}

void test_agent_session() {
    const auto unit = make_view();
    const auto trusted = serialize_view_hir_json(unit);
    const auto sidecar = generate_view_hir_agent_sidecar(trusted);
    ScratchDirectory directory;
    std::filesystem::path view, manifest;
    write_view_pair(directory, trusted, sidecar, view, manifest);

    const auto result = run({
        "--agent", view.string(), "--sidecar", manifest.string(),
        "--snapshot",
        "--act", R"({"steps":[{"ref":"General > Name","action":"set_value","args":["Ada"]}]})",
        "--snapshot",
        "--history",
        "--undo-agent",
        "--snapshot",
    });
    check(result.status == 0 && result.lines.size() == 6, "agent CLI session did not emit ordered results");

    const auto initial = JsonReader(result.lines[0]).read();
    const auto initial_entry = entry_with_label(initial, "Name");
    check(initial_entry && initial_entry->at("section_chain").items().size() == 1);

    const auto acted = JsonReader(result.lines[1]).read();
    check(acted.at("ok").flag());
    check(acted.at("steps").items().size() == 1);
    check(acted.at("steps").items()[0].at("action").text() == "set_value");

    const auto updated = JsonReader(result.lines[2]).read();
    const auto updated_entry = entry_with_label(updated, "Name");
    check(updated_entry && updated_entry->at("value").text() == "Ada");

    const auto history = JsonReader(result.lines[3]).read();
    check(history.items().size() == 1 && history.items()[0].at("value").text() == "Ada");

    const auto undone = JsonReader(result.lines[4]).read();
    check(undone.at("reverted_entry_ids").items().size() == 1);

    const auto restored = JsonReader(result.lines[5]).read();
    const auto restored_entry = entry_with_label(restored, "Name");
    check(restored_entry && restored_entry->at("value").text().empty());
}

void test_pretty_document_sidecar() {
    const auto unit = make_view();
    const auto pretty = pretty_json(serialize_view_hir_json(unit));
    const auto sidecar = generate_view_hir_agent_sidecar(pretty);
    ScratchDirectory directory;
    std::filesystem::path view, manifest;
    write_view_pair(directory, pretty, sidecar, view, manifest);

    const auto result = run({"--agent", view.string(), "--sidecar", manifest.string(), "--snapshot"});
    check(result.status == 0 && result.lines.size() == 1);
    const auto snapshot = JsonReader(result.lines[0]).read();
    check(entry_with_label(snapshot, "Name").has_value());
}

void test_jsonl_record_sidecar() {
    const auto unit = make_view();
    const auto record = serialize_view_hir_json(unit);
    const auto sidecar = generate_view_hir_agent_sidecar(record);
    const auto jsonl = std::string(R"({"schema":"kova.ui_state_schemas.v1"})") + "\n" + record + "\n";
    ScratchDirectory directory;
    std::filesystem::path view, manifest;
    write_view_pair(directory, jsonl, sidecar, view, manifest);

    const auto result = run({"--agent", view.string(), "--sidecar", manifest.string(), "--snapshot"});
    check(result.status == 0 && result.lines.size() == 1);
    const auto snapshot = JsonReader(result.lines[0]).read();
    check(entry_with_label(snapshot, "Name").has_value());
}

} // namespace

int main() {
    test_agent_session();
    test_pretty_document_sidecar();
    test_jsonl_record_sidecar();
}
