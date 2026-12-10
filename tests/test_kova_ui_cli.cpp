#include "kova_client.hpp"
#include "kova/common/sha256.hpp"
#include "kova/obs/agent_stream.hpp"
#include "kova/sema/json.hpp"
#include "kova/view_backend/view_hir.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <source_location>
#include <thread>

namespace {

namespace fs = std::filesystem;
using kova::sema::Json;
using kova::sema::JsonReader;
using kova::ui_tool::Arguments;
using kova::ui_tool::KovaAnalysisWorker;
using kova::ui_tool::KovaClient;
using kova::ui_tool::ProcessOutput;
using kova::ui_tool::ScratchDirectory;
using kova::ui_tool::read_file;
using kova::ui_tool::run_process;
using kova::ui_tool::write_file;
using kova::obs::json_quote;

void require(bool condition, std::string_view message,
             const std::source_location& at = std::source_location::current()) {
    if (condition) return;
    throw std::runtime_error(std::string(at.file_name()) + ':' + std::to_string(at.line()) +
                             ": " + std::string(message));
}

void status(const ProcessOutput& result, int expected,
            const std::source_location& at = std::source_location::current()) {
    require(result.status == expected, "exit " + std::to_string(result.status) + "\n" +
            result.out + result.err, at);
}

class Environment {
public:
    explicit Environment(std::string name) : name_(std::move(name)) {
        if (const auto* previous = std::getenv(name_.c_str())) previous_ = previous;
    }
    ~Environment() { set(previous_.value_or("")); }

    void set(const std::string& value) const {
#if defined(_WIN32)
        _putenv_s(name_.c_str(), value.c_str());
#else
        if (value.empty()) unsetenv(name_.c_str());
        else setenv(name_.c_str(), value.c_str(), 1);
#endif
    }

private:
    std::string name_;
    std::optional<std::string> previous_;
};

int mock_kova(std::string_view command, const Arguments& args) {
    if (command == "build") {
        for (const auto& arg : args) std::cout << arg << '\n';
        return 0;
    }
    if (command == "fmt") return 0; // Leave Props ordering to kova-ui.
    if (command == "lint") {
        const bool directory = fs::is_directory(args.back());
        const auto file = fs::canonical(directory ? fs::path(args.back()) / "sema.kova" : fs::path(args.back()));
        std::string warnings;
        if (directory) {
            warnings = "{\"code\":\"W1000\",\"rule\":\"core-rule\",\"severity\":\"warning\","
                       "\"message\":\"core warning\",\"file\":" + json_quote(file.generic_string()) + '}';
        }
        std::cout << "{\"targets\":[{\"path\":" << json_quote(file.generic_string())
                  << "}],\"errors\":[],\"clean\":true,\"warnings\":[" << warnings << "]}\n";
        return 0;
    }
    if (const auto* analysis = std::getenv("KOVA_UI_TEST_ANALYSIS")) {
        for (const auto& arg : args) {
            if (arg.starts_with("--emit-analysis=")) {
                write_file(arg.substr(16), read_file(analysis));
                if (const auto* marker = std::getenv("KOVA_UI_TEST_STARTUP_SAVE")) {
                    const auto contents = read_file(args.front());
                    if (contents == "// before\n") write_file(args.front(), "// after startup save\n");
                    else write_file(marker, contents);
                }
                return 0;
            }
        }
        return 2;
    }
    if (args == Arguments{"--analysis-worker"}) {
        if (std::getenv("KOVA_UI_TEST_STALL")) {
            std::this_thread::sleep_for(std::chrono::seconds(6));
            return 2;
        }
        if (std::getenv("KOVA_UI_TEST_FALLBACK")) {
            std::cout << "unknown option\n";
            return 2;
        }
        for (std::string line; std::getline(std::cin, line);) {
            const auto request = JsonReader(line).read();
            const auto id = request.at("id").number<unsigned>().value();
            const auto entry = request.at("entry").text();
            const auto overlay = request.at("overlays").at(entry).text();
            require(request.at("filter").text() == "x.ui.view", "worker filter");
            const auto& changed = request.at("changed").items();
            require(changed.size() == 1 && changed.front().text() == entry, "worker changed path");
            const auto output = request.at("output").text();
            require(fs::path(entry).is_absolute() && fs::path(output).is_absolute(), "worker absolute paths");
            std::cout << "{\"id\":" << id;
            if (overlay.empty()) {
                std::cout << ",\"ok\":false,\"error\":\"missing source\",\"diagnostics\":[]";
            } else {
                write_file(output, std::to_string(id) + overlay);
                std::cout << ",\"ok\":true,\"output\":" << json_quote(output) << ",\"elapsed_ms\":0";
            }
            std::cout << "}" << std::endl;
        }
        return 0;
    }
    const auto emit = std::ranges::find_if(args, [](const auto& arg) { return arg.starts_with("--emit-analysis="); });
    if (emit == args.end()) return 2;
    if (std::ranges::find(args, "--analysis-filter=x.ui.view") != args.end() ||
        std::ranges::find(args, "--analysis-filter=x.ui.view,x.ui.state") != args.end()) {
        write_file(emit->substr(16), std::getenv("KOVA_UI_TEST_LEGACY_VIEW") ?
            R"({"schema":"kova.analysis.v1","functions":[]})" : "one-shot");
        return 0;
    }
    if (std::ranges::find(args, "--analysis-filter=view") != args.end()) {
        write_file(emit->substr(16), R"({"schema":"kova.analysis.v1","pointer_bytes":8,"functions":[
            {"name":"legacy_panel","annotations":[{"name":"view","qualified_name":"view"}]}
        ]})");
        return 0;
    }
    if (fs::path(args[0]).filename() == "sema.kova" && std::getenv("KOVA_UI_TEST_EFFECT")) {
        write_file(emit->substr(16), R"({"schema":"kova.analysis.v1","functions":[
            {"name":"fetch_user","qualified_name":"app.fetch_user","effects":{"may_suspend":true}}
        ]})");
        return 0;
    }
    if (fs::path(args[0]).filename() == "native.kova") {
        write_file(emit->substr(16), R"({"schema":"kova.analysis.v1","pointer_bytes":8,"functions":[]})");
        return 0;
    }
    return 1;
}

struct FormatCase {
    std::string_view name, source, formatted;
};

const FormatCase formats[] = {
    {"format.kova", R"(
@view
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
)", R"(@view
fn panel() -> UiNode {
    let children = UiChildren.from_slice([child])
    return Column(ColumnProps {
        text: "title",
        style: Style { padding: padding, flex: 1.0 },
        macos: macos_opts,
        on_click: || refresh(),
        children: children,
    })
}
)"},
    {"nested.kova", R"(
@view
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
)", R"(@view
fn panel() -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([Text(TextProps {
            text: "hi",
            style: Style { flex: 1.0 },
            children: [],
        })]),
        style: Style { flex: 1.0 },
    })
}
)"},
    {"spread.kova", R"(
@view
fn panel(base: ColumnProps) -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([]),
        ..base,
        style: Style { flex: 1.0 },
    })
}
)", R"(@view
fn panel(base: ColumnProps) -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([]),
        ..base,
        style: Style { flex: 1.0 },
    })
}
)"},
    {"comment.kova", R"(
@view
fn panel() -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([]),
        // keep this annotation attached
        style: Style { flex: 1.0 },
    })
}
)", R"(@view
fn panel() -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([]),
        // keep this annotation attached
        style: Style { flex: 1.0 },
    })
}
)"},
};

size_t position(std::string_view text, std::string_view needle, size_t start = 0) {
    const auto found = text.find(needle, start);
    require(found != text.npos, needle);
    return found;
}

void check_props_order(std::string_view name, std::string_view result) {
    if (name == "format.kova") {
        require(position(result, "text:") < position(result, "style:") &&
                position(result, "style:") < position(result, "macos:") &&
                position(result, "macos:") < position(result, "on_click:") &&
                position(result, "on_click:") < position(result, "children:"), "canonical order");
    } else if (name == "nested.kova") {
        const auto inner = position(result, "text: \"hi\"");
        require(position(result, "style:", inner) < position(result, "children:", inner), "nested order");
    } else if (name == "spread.kova") {
        require(position(result, "children:") < position(result, "..base") &&
                position(result, "..base") < position(result, "style:"), "spread order");
    } else {
        require(position(result, "children:") < position(result, "// keep") &&
                position(result, "// keep") < position(result, "style:"), "comment order");
    }
}

void test_format(const fs::path& tool, const fs::path& fixture, bool mock = false) {
    const auto directory = fixture / "fmt";
    fs::create_directory(directory);
    for (const auto& format : formats) {
        const auto file = directory / format.name;
        write_file(file, format.source);
        const auto preview = run_process(tool, {"fmt", "--stdout", file.string()});
        status(preview, 0);
        require(read_file(file) == format.source, "--stdout changed the input");
        check_props_order(format.name, preview.out);
        if (!mock) require(preview.out == format.formatted, "formatter bytes differ from Stage-1");
        const auto check = run_process(tool, {"fmt", "--check", file.string()});
        status(check, preview.out == format.source ? 0 : 1);
        require(read_file(file) == format.source, "--check changed the input");
        status(run_process(tool, {"fmt", file.string()}), 0);
        require(read_file(file) == preview.out, "fmt and --stdout differ");
        status(run_process(tool, {"fmt", "--check", file.string()}), 0);
    }

    for (const auto& format : formats) write_file(directory / format.name, format.source);
    status(run_process(tool, {"fmt", directory.string()}), 0);
    status(run_process(tool, {"fmt", "--check", directory.string()}), 0);
    for (const auto& format : formats) check_props_order(format.name, read_file(directory / format.name));
}

struct Finding {
    std::string_view code, rule, message, span;
    bool use_last = false;
};

constexpr Finding nesting{
    "W1220", "ui-max-nesting-depth",
    "View nesting depth 5 exceeds 4; extract a named private `@view` helper function.", "EProps"};
constexpr Finding compute{
    "W1221", "ui-inline-complex-compute",
    "Inline `match` in a Props field; hoist it to `let xxx = memo(|| ...)` at the top of the `@view` function.",
    "match"};
constexpr Finding click{
    "W1222", "ui-non-void-handler",
    "`on_click` returns `bool`; event handlers must return `void`. Move blocking guards into a "
    "reactive `Rx[bool]` property such as `can_pop`.", "on_click", true};
constexpr Finding open_handler{
    "W1222", "ui-non-void-handler",
    "`on_open` returns `bool`; event handlers must return `void`. Move blocking guards into a "
    "reactive `Rx[bool]` property such as `can_pop`.", "on_open"};
constexpr Finding map_key{
    "W1223", "ui-missing-list-key",
    "Dynamic `.map(...)` inside `@view` has no stable identity; use `Each` or `VirtualList` with a `key:` field.",
    ".map"};
constexpr Finding each_key{
    "W1223", "ui-missing-list-key",
    "`EachProps` requires a stable `key:` field so dynamic lists rebuild by identity.", "EachProps"};

Finding suspend(std::string_view span) {
    for (const auto& finding : {
        Finding{"W1224", "ui-suspending-view",
                "`@view` functions must not suspend or block; move `sleep` into a non-view task and update the view through a signal.", "sleep"},
        Finding{"W1224", "ui-suspending-view",
                "`@view` functions must not suspend or block; move `http` into a non-view task and update the view through a signal.", "http"},
        Finding{"W1224", "ui-suspending-view",
                "`@view` functions must not suspend or block; move `await` into a non-view task and update the view through a signal.", "await"},
        Finding{"W1224", "ui-suspending-view",
                "`@view` functions must not suspend or block; move `fetch_user` into a non-view task and update the view through a signal.", "fetch_user"},
    }) {
        if (finding.span == span) return finding;
    }
    throw std::invalid_argument("unknown suspension fixture");
}

struct LintCase {
    std::string_view name, source;
    std::optional<Finding> expected = {};
};

const LintCase lints[] = {
    {"clean.kova", R"(
@view
fn order_panel(state: ref OrderViewModel) -> UiNode {
    let header_title = memo(|| f"active orders: {state.total.get()}")
    return Column(ColumnProps {
        text: header_title.rx(),
        style: Style { padding: Edges.all(16), flex: 1.0 },
        macos: macos_opts,
        desktop: Some(DesktopProps { window_drag: true }),
        on_click: || refresh(),
        children: UiChildren.from_slice([
            Text(TextProps { text: header_title.rx(), font: FontToken.TitleMd }),
            VirtualList(VirtualListProps[OrderRowModel, OrderId] {
                items: state.orders,
                row_height: 56,
                key: |item| item.id,
                render_row: |item| order_row_card(item),
            }),
        ]),
    })
}
)"},
    {"normal.kova", R"(
fn normal(rows: Vec[Row]) -> Vec[String] {
    let mut out = rows.map(|row| row.name)
    for row in rows {
        out.push(row.label)
    }
    match rows.len() {
        0 => { return [] },
        _ => {},
    }
    return out
}
)"},
    {"deep.kova", R"(
@view
fn deep() -> UiNode {
    return A(AProps {
        children: [B(BProps {
            children: [C(CProps {
                children: [D(DProps {
                    children: [E(EProps { children: [] })],
                })],
            })],
        })],
    })
}
)", nesting},
    {"shallow.kova", R"(
@view
fn shallow() -> UiNode {
    return A(AProps {
        children: [B(BProps {
            children: [C(CProps {
                children: [D(DProps { children: [] })],
            })],
        })],
    })
}
)"},
    {"inline.kova", R"(
@view
fn panel(state: State) -> UiNode {
    return Text(TextProps {
        text: match state.mode {
            Mode.A => "a",
            Mode.B => "b",
        },
        font: FontToken.Body,
    })
}
)", compute},
    {"inline_clean.kova", R"(
@view
fn panel(state: State) -> UiNode {
    let label = memo(|| match state.mode {
        Mode.A => "a",
        Mode.B => "b",
    })
    return Text(TextProps { text: label.rx(), font: FontToken.Body })
}
)"},
    {"handler.kova", R"(
struct ButtonProps {
    pub label: String,
    pub on_click: fn() -> void,
}

@view
fn panel() -> UiNode {
    return Button(ButtonProps {
        label: "save",
        on_click: || -> bool { return true },
    })
}
)", click},
    {"handler_decl.kova", R"(
struct DialogProps {
    pub on_open: fn() -> bool,
    pub on_close: fn() -> void,
}
)", open_handler},
    {"map.kova", R"(
@view
fn panel(rows: Vec[Row]) -> UiNode {
    return Column(ColumnProps {
        children: rows.map(|row| Text(TextProps { text: row.name })),
    })
}
)", map_key},
    {"each_missing.kova", R"(
@view
fn panel(rows: Vec[Row]) -> UiNode {
    return Each(EachProps[Row] {
        items: rows,
        render: |row| Text(TextProps { text: row.name }),
    })
}
)", each_key},
    {"each_keyed.kova", R"(
@view
fn panel(rows: Vec[Row]) -> UiNode {
    return Each(EachProps[Row] {
        items: rows,
        key: |row| row.id,
        render: |row| Text(TextProps { text: row.name }),
    })
}
)"},
    {"sleep.kova", R"(
@view
fn panel() -> UiNode {
    sleep(10)
    return Text(TextProps { text: "done" })
}
)", suspend("sleep")},
    {"http.kova", R"(
@view
fn panel() -> UiNode {
    let data = http.get("https://example.test")
    return Text(TextProps { text: data })
}
)", suspend("http")},
    {"await.kova", R"(
@view
fn panel() -> UiNode {
    await fetch()
    return Text(TextProps { text: "done" })
}
)", suspend("await")},
    {"sema.kova", R"(
@view
fn panel() -> UiNode {
    let user = fetch_user(42)
    return Text(TextProps { text: user.name })
}
)"},
    {"progressive.kova", R"(
@view
fn panel() -> UiNode {
    sleep(1)
    return Text(TextProps { text: "done" })
}
)", suspend("sleep")},
    {"json.kova", R"(
@view
fn panel() -> UiNode {
    sleep(1)
    return Text(TextProps { text: "done" })
}
)", suspend("sleep")},
};

void check_lint(const Json& warning, const Finding& expected, std::string_view source, const fs::path& file) {
    const auto offset = expected.use_last ? source.rfind(expected.span) : position(source, expected.span);
    const auto before = source.substr(0, offset);
    const auto line = static_cast<size_t>(std::ranges::count(before, '\n')) + 1;
    const auto last_line = before.rfind('\n');
    const auto col = last_line == before.npos ? offset + 1 : offset - last_line;
    const auto number = [&](std::string_view field) { return warning.at(field).number<size_t>(); };
    const auto raw = warning.raw_json();
    require(warning.at("code").text() == expected.code, raw);
    require(warning.at("rule").text() == expected.rule, raw);
    require(warning.at("severity").text() == "warning", raw);
    require(warning.at("message").text() == expected.message, raw);
    require(warning.at("file").text() == fs::canonical(file).generic_string(), raw);
    require(number("offset") == offset && number("length") == expected.span.size(), raw);
    require(number("line") == line && number("col") == col &&
            number("end_line") == line && number("end_col") == col + expected.span.size(), raw);
}

void test_lint(const fs::path& tool, const fs::path& fixture) {
    const LintCase* semantic = nullptr;
    for (const auto& lint : lints) {
        const auto file = fixture / lint.name;
        write_file(file, lint.source);
        const auto result = run_process(tool, {"lint", "--format=json", file.string()});
        status(result, 0);
        const auto report = JsonReader(result.out).read();
        const auto& warnings = report.at("warnings").items();
        require(warnings.size() == (lint.expected ? 1 : 0), result.out);
        if (lint.expected) check_lint(warnings.front(), *lint.expected, lint.source, file);
        if (lint.name == "sema.kova") semantic = &lint;
    }

    require(semantic, "missing semantic lint fixture");
    const auto directory = fixture / "effect";
    fs::create_directory(directory);
    const auto file = directory / semantic->name;
    write_file(file, semantic->source);
    const Environment effect("KOVA_UI_TEST_EFFECT");
    effect.set("1");
    const auto result = run_process(tool, {"lint", "--format=json", "--deny-warnings", directory.string()});
    status(result, 1);
    const auto report = JsonReader(result.out).read();
    const auto& warnings = report.at("warnings").items();
    require(warnings.size() == 2 && report.at("warning_count").number<int>() == 2 && !report.at("clean").flag(), result.out);
    require(warnings[0].at("code").text() == "W1000", result.out);
    check_lint(warnings[1], suspend("fetch_user"), semantic->source, file);
    const auto human = run_process(tool, {"lint", file.string()});
    status(human, 0);
    require(human.out.find("warning[W1224] ui-suspending-view") != std::string::npos, human.out);
}

void test_worker(const fs::path& fixture) {
    const KovaClient client({});
    const auto entry = fixture / "sema.kova";
    const auto output = fixture / "analysis.json";
    KovaAnalysisWorker worker(client);
    status(worker.check(entry, output, "x.ui.view", {{entry.string(), "first edit"}}, {entry}), 0);
    require(read_file(output) == "1first edit", "worker did not receive the first overlay");
    const auto failed = worker.check(entry, output, "x.ui.view", {}, {entry});
    status(failed, 1);
    require(JsonReader(failed.err).read().at("error").text() == "missing source", "worker error lost");
    require(!fs::exists(output), "failed check reused a stale analysis file");
    status(worker.check(entry, output, "x.ui.view", {{entry.string(), "second edit"}}, {entry}), 0);
    require(read_file(output) == "3second edit", "worker session did not survive a check error");

    const Environment fallback("KOVA_UI_TEST_FALLBACK");
    fallback.set("1");
    KovaAnalysisWorker old_compiler(client);
    status(old_compiler.check(entry, output, "x.ui.view"), 0);
    require(read_file(output) == "one-shot", "unsupported worker did not fall back to a one-shot check");
    fallback.set("");
    status(old_compiler.check(entry, output, "x.ui.view"), 0);
    require(read_file(output) == "one-shot", "unsupported worker was retried");
    const Environment legacy_view("KOVA_UI_TEST_LEGACY_VIEW");
    legacy_view.set("1");
    const auto recovered = old_compiler.check(entry, output, "x.ui.view,x.ui.state");
    status(recovered, 0);
    require(recovered.legacy_bare_views && recovered.legacy_bundled_sources.has_value() &&
            JsonReader(read_file(output)).read().at("functions").items().size() == 1,
            "legacy annotation was dropped");
}

void test_worker_write_timeout(const fs::path& fixture) {
    using namespace std::chrono_literals;
    const Environment stall("KOVA_UI_TEST_STALL");
    stall.set("1");
    const KovaClient client({});
    KovaAnalysisWorker worker(client, 300ms);
    const auto entry = fixture / "stalled.kova";
    const auto output = fixture / "timeout.json";
    const auto start = std::chrono::steady_clock::now();
    status(worker.check(entry, output, "x.ui.view", {{entry.string(), std::string(4 * 1024 * 1024, ' ')}}, {entry}), 0);
    require(std::chrono::steady_clock::now() - start < 4s, "stalled worker write exceeded its deadline");
    require(read_file(output) == "one-shot", "write timeout did not fall back to one-shot analysis");
}

void test_bare_compiler_path(const fs::path& fixture) {
    const auto prefix = fixture / "path-compiler";
    const auto bin = prefix / "bin";
    const auto library = prefix / "x" / "ui";
    fs::create_directories(bin);
    fs::create_directories(library);
#if defined(_WIN32)
    const auto compiler = bin / "kova.exe";
#else
    const auto compiler = bin / "kova";
#endif
    write_file(compiler, "mock compiler\n");
#if !defined(_WIN32)
    fs::permissions(compiler, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add);
#endif
    const auto source_path = library / "controls.kova";
    constexpr std::string_view source_text = "pub fn controls() -> void {}\n";
    write_file(source_path, source_text);
    const auto source_json =
        R"json({"id":1,"package":"x.ui","from_dependency":false,
                 "path":"x/ui/controls.kova","content_sha256":")json" +
        kova::common::sha256_hex(source_text) + R"json("})json";
    const auto source = JsonReader(source_json).read();

    std::string path_value = bin.string();
    if (const auto* previous = std::getenv("PATH"); previous && *previous) {
#if defined(_WIN32)
        path_value += ';';
#else
        path_value += ':';
#endif
        path_value += previous;
    }
    const Environment path("PATH");
    path.set(path_value);
    const Environment compiler_override("KOVA_BIN");
    compiler_override.set("kova");

    const KovaClient client({});
    std::error_code client_error, compiler_error;
    const auto resolved = fs::weakly_canonical(client.executable(), client_error);
    const auto expected = fs::weakly_canonical(compiler, compiler_error);
    require(!client_error && !compiler_error && resolved == expected,
            "bare compiler was not resolved through PATH");
    require(client.verify_bundled_ui_source(prefix, source),
            "PATH-resolved compiler library root was not verified");
}

void test_sim_and_dev(const fs::path& tool, const fs::path& simulator, const fs::path& fixture) {
    using namespace kova::view_backend;
    const auto directory = fixture / "preview";
    fs::create_directory(directory);
    const auto hir = directory / "hello.view_hir.json";
    ViewHirUnit unit;
    unit.view_id = 42;
    unit.module = "sample";
    unit.fn_name = "hello";
    unit.target_abi_id = 65536 + sizeof(void*);
    ViewNode node{};
    node.structural_slot_id = 1;
    node.primitive = PrimitiveKind::Text;
    node.props = {{PropertyId::Text, DirtyTier::DIRTY_LAYOUT, {CodecId::GermanString24, 0, "Hello CLI"}}};
    unit.templates = {{0, {node}}};
    write_file(hir, serialize_view_hir_json(unit));

    const auto trace = run_process(tool, {"sim", "--trace", hir.string()});
    if (simulator.empty()) {
        status(trace, 2);
        require(trace.err.find("KOVA_ENABLE_UI_SIM=ON") != std::string::npos, trace.err);
    } else {
        status(trace, 0);
        const auto reference = run_process(simulator, {"--trace", hir.string()});
        status(reference, 0);
        const auto actual = JsonReader(trace.out).read();
        const auto expected = JsonReader(reference.out).read();
        for (const auto* record : {&actual, &expected}) {
            const auto elapsed = record->at("frame_ms").number<double>();
            const auto budget = record->at("frame_budget_ms").number<double>();
            require(elapsed && *elapsed >= 0 && budget == 8.33, "invalid simulator frame timing");
            require(record->at("frame_within_budget").flag() == (*elapsed <= *budget),
                    "incorrect simulator frame budget result");
        }
        const auto fields = actual.fields();
        require(fields.size() == expected.fields().size(), "simulator trace shape differs");
        for (const auto& [key, value] : fields) {
            if (key == "frame_ms" || key == "frame_within_budget") continue;
            require(value == expected.at(key), "simulator trace differs for " + std::string(key));
        }
    }

    const auto dev = run_process(tool, {"dev", directory.string(), "--port", "0", "--agent-stream", "--once"});
    status(dev, 0);
    const auto ready = JsonReader(dev.out).read();
    require(ready.at("event").text() == "dev_ready" &&
            ready.at("port").number<unsigned>().value_or(0) != 0, dev.out);
}

fs::path write_event_analysis(const fs::path& fixture) {
    const auto analysis = fixture / "events.analysis.json";
    write_file(analysis, R"json({
      "schema":"kova.analysis.v1","pointer_bytes":8,
      "sources":[{"id":1,"package":"x.ui","from_bundled":true}],
      "functions":[{
        "name":"page","package":"events","link_name":"page",
        "annotations":[{"qualified_name":"x.ui.view"}],
        "kir_body":[["FN","page","struct:UiNode"],["RET",["call","Input",["struct","InputProps",
          "value=",["call","$impl.Rx.const$str",["str","\"Initial\""]],
          "on_click=",["wrap","some","opt:",["closure:",[],":",["void"]],
            ["CLOSURE",["closure:",[],":",["void"]],"clicked"]],
          "on_input=",["wrap","some","opt:",["closure:",[["str"]],":",["void"]],
            ["CLOSURE",["closure:",[["str"]],":",["void"]],"changed"]]]]]]
      }],
      "symbols":[
        {"name":"Input","link_name":"Input","package":"x.ui","span":{"source_id":1}},
        {"name":"clicked","link_name":"clicked","package":"events","pub":true,"return_type":"void"},
        {"name":"changed","link_name":"changed","package":"events","pub":true,"return_type":"void",
         "params":[{"type":"String","type_ref":"str"}]}
      ]
    })json");
    return analysis;
}

void test_ssr_events(const fs::path& tool, const fs::path& fixture) {
    const auto directory = fixture / "event-preview";
    fs::create_directory(directory);
    const auto source = directory / "main.kova";
    write_file(source, "// See the compiler analysis fixture.\n");
    const Environment analysis_override("KOVA_UI_TEST_ANALYSIS");
    analysis_override.set(write_event_analysis(fixture).string());
    const auto web = fixture / "event-web";
    const auto hir = fixture / "events.view_hir.json";
    status(run_process(tool, {"build", source.string(), "--target=web", "-o", web.string(),
                              "--emit-view-hir=" + hir.string()}), 0);
    const auto unit = kova::view_backend::parse_view_hir_json(read_file(hir));
    const auto html = read_file(web / "index.html");
    require(fs::is_regular_file(web / "kova-ui-a11y.mjs"), "accessibility module missing from Web output");
    const auto& bindings = unit.templates.at(0).nodes.at(0).event_bindings;
    require(bindings.size() == 2, "expected both lowered events");
    for (const auto& [id, callback] : bindings) {
        const auto name = std::array{"click", "input"}.at(id);
        const auto symbol = std::to_string(unit.callback_imports.at(callback).callback_id);
        require(html.find(std::string("data-kova-on-") + name + "=\"0:" + symbol + ":\"") != html.npos, html);
    }
    const auto dev = run_process(tool, {"dev", directory.string(), "--once", "--agent-stream"});
    status(dev, 0);
    require(JsonReader(dev.out).read().at("event").text() == "dev_ready", dev.out);
}

void test_preview_startup_save(const fs::path& tool, const fs::path& fixture) {
    const auto directory = fixture / "startup-preview";
    fs::create_directory(directory);
    write_file(directory / "main.kova", "// before\n");
    const auto marker = fixture / "startup-reanalyzed.txt";
    const Environment analysis_override("KOVA_UI_TEST_ANALYSIS");
    const Environment startup_save("KOVA_UI_TEST_STARTUP_SAVE");
    analysis_override.set(write_event_analysis(fixture).string());
    startup_save.set(marker.string());
    const auto dev = run_process(tool, {"dev", directory.string(), "--once", "--agent-stream"});
    status(dev, 0);
    require(JsonReader(dev.out).read().at("event").text() == "dev_ready", dev.out);
    require(fs::is_regular_file(marker) && read_file(marker) == "// after startup save\n",
            "preview became ready without analyzing the startup save");
}

void test_format_closure_parameters(const fs::path& tool, const fs::path& fixture) {
    const auto file = fixture / "closure.kova";
    constexpr auto closure = "on_calculate: |left: Pair[i64, i64], right: i64| right";
    write_file(file, std::string("fn panel() -> UiNode {\n"
                                 "    return Panel(PanelProps {\n"
                                 "        children: [],\n"
                                 "        ") + closure + ",\n"
                                 "        style: Style { flex: 1.0 },\n"
                                 "    })\n"
                                 "}\n");
    const auto formatted = run_process(tool, {"fmt", "--stdout", file.string()});
    status(formatted, 0);
    const auto style = position(formatted.out, "style:");
    const auto handler = position(formatted.out, closure);
    const auto children = position(formatted.out, "children:");
    require(style < handler && handler < children, formatted.out);
    write_file(file, formatted.out);
    status(run_process(tool, {"fmt", "--check", file.string()}), 0);
}

void test_sim_child_views(const fs::path& tool, const fs::path& fixture) {
    const auto analysis = fixture / "children.analysis.json";
    write_file(analysis, R"json({
      "schema":"kova.analysis.v1","pointer_bytes":8,
      "sources":[{"id":1,"package":"x.ui","from_bundled":true}],
      "functions":[{
        "name":"child","package":"sample","link_name":"child",
        "annotations":[{"qualified_name":"x.ui.view"}],
        "kir_body":[["FN","child","struct:UiNode"],["RET",["call","Input",["struct","InputProps",
          "value=",["call","$impl.Rx.const$str",["str","\"Mounted child\""]]]]]]
      },{
        "name":"root","package":"sample","link_name":"root",
        "annotations":[{"qualified_name":"x.ui.view"}],
        "kir_body":[["FN","root","struct:UiNode"],["RET",["call","child"]]]
      }],
      "symbols":[{"name":"Input","link_name":"Input","package":"x.ui","span":{"source_id":1}}]
    })json");
    const Environment analysis_override("KOVA_UI_TEST_ANALYSIS");
    analysis_override.set(analysis.string());
    const auto source = fixture / "children.kova";
    write_file(source, "// See the compiler analysis fixture.\n");
    const auto hir = fixture / "children.jsonl";
    status(run_process(tool, {"check", source.string(), "--emit-view-hir=" + hir.string()}), 0);
    const auto trace = run_process(tool, {"sim", "--trace", hir.string()});
    status(trace, 0);
    const auto result = JsonReader(trace.out).read();
    std::optional<unsigned> root, child;
    bool child_text = false;
    for (const auto& op : result.at("ops").items()) {
        if (op.at("op").text() == "CreateNode") {
            const auto parent = op.at("parent").number<unsigned>();
            if (root && parent == root) child = op.at("node_id").number<unsigned>();
            else root = op.at("node_id").number<unsigned>();
        }
        if (child && op.at("node_id").number<unsigned>() == child && op.at("text").text() == "Mounted child")
            child_text = true;
    }
    require(child_text, trace.out);

    auto record = read_file(hir);
    record.resize(position(record, "\n"));
    record.insert(1, "\n");
    write_file(hir, record);
    const auto single = run_process(tool, {"sim", "--trace", hir.string()});
    status(single, 0);
    require(single.out.find("Mounted child") != single.out.npos, single.out);
}

void test_native_runtime_selection(const fs::path& tool, const fs::path& fixture) {
    const auto source = fixture / "native.kova";
    write_file(source, "pub fn main() -> void {}\n");
    const auto native = run_process(tool, {"build", source.string()});
    status(native, 0);
    require(native.out.find("--link-lib=") != native.out.npos &&
            native.out.find("libkova_kview_rt.a") != native.out.npos, native.out);

    const auto prefix = fixture / "install";
    const auto bin = prefix / "bin";
    fs::create_directories(bin);
    const auto installed = bin / tool.filename();
    fs::copy_file(tool, installed);
    constexpr auto archive = "libkova_kview_rt.a";
    constexpr auto target = "riscv64-unknown-linux-gnu";
    write_file(bin / archive, "host archive");
    const Arguments build{"build", source.string(), std::string("--target=") + target};
    const auto missing = run_process(installed, build);
    status(missing, 1);
    require(missing.out.empty() && missing.err.find(target) != missing.err.npos &&
            missing.err.find(archive) != missing.err.npos, missing.err);

    const auto runtime = prefix / "lib" / target / archive;
    fs::create_directories(runtime.parent_path());
    write_file(runtime, "target archive");
    const auto cross = run_process(installed, build);
    status(cross, 0);
    require(cross.out.find("--link-lib=" + fs::canonical(runtime).string() + '\n') != cross.out.npos, cross.out);
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc >= 2) {
            const std::string_view mode = argv[1];
            if (mode == "build" || mode == "fmt" || mode == "lint" || mode == "check")
                return mock_kova(mode, Arguments(argv + 2, argv + argc));
            if (mode == "--mock" && argc == 3) {
                const ScratchDirectory fixture;
                const Environment compiler_override("KOVA_BIN");
                compiler_override.set(fs::absolute(argv[0]).string());
                test_ssr_events(fs::absolute(argv[2]), fixture.path());
                test_preview_startup_save(fs::absolute(argv[2]), fixture.path());
                test_format_closure_parameters(fs::absolute(argv[2]), fixture.path());
                test_format(fs::absolute(argv[2]), fixture.path(), true);
                test_sim_child_views(fs::absolute(argv[2]), fixture.path());
                test_native_runtime_selection(fs::absolute(argv[2]), fixture.path());
                return 0;
            }
        }
        require(argc == 4, "expected paths to kova-ui, kova, and the optional simulator");
        const fs::path tool = fs::absolute(argv[1]);
        const fs::path compiler = fs::absolute(argv[2]);
        const fs::path simulator = argv[3];
        const ScratchDirectory fixture;
        const Environment compiler_override("KOVA_BIN");
        compiler_override.set("");
        const auto help = run_process(tool, {"--help"});
        status(help, 0);
        for (const auto command : {"check", "dev", "fmt", "lint", "sim", "build"})
            require(help.out.find(command) != std::string::npos, help.out);
        const auto direct_short = run_process(tool, {"-h"});
        status(direct_short, 0);
        require(direct_short.out == help.out, direct_short.out);
        const auto dispatched = run_process(compiler, {"ui", "--help"});
        status(dispatched, 0);
        require(dispatched.out == help.out, dispatched.out);
        test_format(tool, fixture.path());
        test_sim_and_dev(tool, simulator, fixture.path());

        compiler_override.set(fs::absolute(argv[0]).string());
        test_format(tool, fixture.path(), true);
        test_lint(tool, fixture.path());
        test_worker(fixture.path());
        test_worker_write_timeout(fixture.path());
        test_bare_compiler_path(fixture.path());
        std::cout << "kova-ui CLI tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
