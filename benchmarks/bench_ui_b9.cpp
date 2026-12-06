#include "kova/dev/dev_daemon.hpp"
#include "kova/view_backend/html_emitter.hpp"
#include "kova/view_backend/kview_wire.hpp"
#include "kova/view_backend/view_hir.hpp"
#include "view_hir_lowerer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <random>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace kova::dev;
using namespace kova::view_backend;
using Clock = std::chrono::steady_clock;

constexpr size_t kSsrDynamicNodes = 1000;
constexpr size_t kDefaultPackages = 50;

void check(bool condition, std::string_view message = "check failed",
           const std::source_location location = std::source_location::current()) {
    if (condition) return;
    throw std::runtime_error(std::string(location.file_name()) + ':' +
                             std::to_string(location.line()) + ": " + std::string(message));
}

struct Options {
    size_t ssr_iterations = 301;
    size_t ssr_warmup = 64;
    size_t refresh_iterations = 21;
    size_t refresh_warmup = 1;
    size_t packages = kDefaultPackages;
    double ssr_p95_budget_us = 50;
    double refresh_p95_budget_ms = 10;
    bool smoke = false;
    bool json = false;
    bool enforce_budget = false;
};

size_t parse_size(std::string_view value, std::string_view flag) {
    size_t parsed_value = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), parsed_value);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || parsed_value == 0)
        throw std::invalid_argument("invalid " + std::string(flag));
    return parsed_value;
}

double parse_double(std::string_view value, std::string_view flag) {
    double parsed_value = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), parsed_value);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
        !std::isfinite(parsed_value) || parsed_value <= 0)
        throw std::invalid_argument("invalid " + std::string(flag));
    return parsed_value;
}

Options parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const auto value = [&](std::string_view flag) -> std::string_view {
            if (arg.starts_with(flag) && arg.size() > flag.size() &&
                (arg[flag.size()] == '=' || arg[flag.size()] == ':'))
                return arg.substr(flag.size() + 1);
            if (arg == flag && i + 1 < argc) return argv[++i];
            throw std::invalid_argument("missing value for " + std::string(flag));
        };
        if (arg == "--help" || arg == "-h") {
            std::cout
                << "usage: kova_ui_b9_bench [--iterations=N] [--warmup=N] [--packages=N]\n"
                   "       [--smoke] [--json] [--check]\n"
                   "       [--ssr-budget-us=N] [--refresh-budget-ms=N]\n";
            std::exit(0);
        }
        if (arg == "--json") options.json = true;
        else if (arg == "--check") options.enforce_budget = true;
        else if (arg == "--smoke") {
            options.smoke = true;
            options.ssr_iterations = 5;
            options.ssr_warmup = 1;
            options.refresh_iterations = 3;
            options.refresh_warmup = 1;
        } else if (arg == "--iterations" || arg.starts_with("--iterations=")) {
            options.ssr_iterations = parse_size(value("--iterations"), "--iterations");
        } else if (arg == "--warmup" || arg.starts_with("--warmup=")) {
            options.ssr_warmup = parse_size(value("--warmup"), "--warmup");
        } else if (arg == "--refresh-iterations" || arg.starts_with("--refresh-iterations=")) {
            options.refresh_iterations = parse_size(value("--refresh-iterations"),
                                                    "--refresh-iterations");
        } else if (arg == "--packages" || arg.starts_with("--packages=")) {
            options.packages = parse_size(value("--packages"), "--packages");
        } else if (arg == "--ssr-budget-us" || arg.starts_with("--ssr-budget-us=")) {
            options.ssr_p95_budget_us = parse_double(value("--ssr-budget-us"), "--ssr-budget-us");
        } else if (arg == "--refresh-budget-ms" || arg.starts_with("--refresh-budget-ms=")) {
            options.refresh_p95_budget_ms = parse_double(value("--refresh-budget-ms"),
                                                         "--refresh-budget-ms");
        } else {
            throw std::invalid_argument("unknown benchmark argument '" + std::string(arg) + "'");
        }
    }
    return options;
}

struct Summary {
    double throughput = 0;
    double p50 = 0;
    double p95 = 0;
    double maximum = 0;
};

Summary summarize(std::vector<double> samples, double total_seconds, double units_per_iteration) {
    check(!samples.empty(), "benchmark has no samples");
    std::ranges::sort(samples);
    const auto percentile = [&](double fraction) {
        const auto index = static_cast<size_t>(
            std::ceil(fraction * static_cast<double>(samples.size())) - 1.0);
        return samples[std::min(index, samples.size() - 1)];
    };
    return {
        .throughput = total_seconds > 0
            ? units_per_iteration * static_cast<double>(samples.size()) / total_seconds
            : 0,
        .p50 = percentile(0.50),
        .p95 = percentile(0.95),
        .maximum = samples.back(),
    };
}

ExprInstruction literal(CodecId codec, uint64_t bits) {
    return {ExprOp::Literal, {codec, bits, {}}, 0};
}

ExprInstruction field(uint32_t index) {
    return {ExprOp::ReadField, {}, index};
}

ViewNode node(uint32_t slot, PrimitiveKind kind = PrimitiveKind::View) {
    ViewNode value;
    value.structural_slot_id = slot;
    value.primitive = kind;
    return value;
}

ViewHirUnit ssr_fixture() {
    ViewHirUnit hir;
    hir.field_imports = {{7, 1, CodecId::U32, 4, 0, 4}, {8, 1, CodecId::U32, 4, 0, 4}};
    auto root = node(30, PrimitiveKind::Scroll);
    root.children = {{ChildKind::Each, 10, kNoIndex, 451, {field(0)}}};
    auto row = node(99, PrimitiveKind::Text);
    row.rx_bindings = {{PropertyId::Text, DirtyTier::DIRTY_LAYOUT, {field(1)}}};
    hir.templates = {{4, {root}}, {10, {row}}};
    return hir;
}

struct SsrList {
    uint32_t length = kSsrDynamicNodes;
    std::array<uint32_t, kSsrDynamicNodes> rows{};
};

struct SsrResult {
    Summary timings;
    size_t output_bytes = 0;
    size_t nodes = kSsrDynamicNodes;
};

SsrResult benchmark_ssr(const Options& options) {
    const auto compiled = compile_view_hir_to_ssr(ssr_fixture());
    SsrList list;
    for (uint32_t i = 0; i < list.length; ++i) list.rows[i] = 70000 + i;
    std::vector<char> arena(512 * 1024);
    const auto scratch = std::span(arena).first(128 * 1024);
    SsrBuffer output{std::span(arena).subspan(scratch.size())};
    const SsrDataSource source{
        .context = &list,
        .read_field = [](void* context, const FieldImport& import,
                         const SsrRowScope* row) noexcept -> std::span<const std::byte> {
            const auto& values = *static_cast<SsrList*>(context);
            if (import.owner_type_id == 7)
                return std::as_bytes(std::span(&values.length, 1));
            return std::as_bytes(std::span(&values.rows[row->index], 1));
        },
        .scratch = scratch,
    };
    const auto render = [&] {
        output.reset();
        return render_ssr_stream(compiled, source, output);
    };
    check(render() == SsrRenderResult::Ok, "SSR benchmark render failed");
    check(output.written().find("<!--k:99-->70999<!--/k:99-->") != output.written().npos,
          "SSR benchmark output is incomplete");
    for (size_t i = 0; i < options.ssr_warmup; ++i)
        check(render() == SsrRenderResult::Ok, "SSR warmup render failed");

    std::vector<double> samples;
    samples.reserve(options.ssr_iterations);
    const auto total_start = Clock::now();
    for (size_t i = 0; i < options.ssr_iterations; ++i) {
        const auto start = Clock::now();
        check(render() == SsrRenderResult::Ok, "SSR measured render failed");
        const auto end = Clock::now();
        samples.push_back(std::chrono::duration<double, std::micro>(end - start).count());
    }
    const auto total_seconds = std::chrono::duration<double>(Clock::now() - total_start).count();
    return {
        .timings = summarize(std::move(samples), total_seconds, 1.0),
        .output_bytes = output.size(),
        .nodes = kSsrDynamicNodes,
    };
}

void import_child(ViewHirUnit& parent, const ViewHirUnit& child, uint32_t slot) {
    parent.templates.front().nodes.front().children.push_back({
        ChildKind::View, static_cast<uint32_t>(parent.child_imports.size()), kNoIndex, slot, {},
    });
    parent.child_imports.push_back({child.view_id, 0x1234, child.module});
}

class TempWorkspace {
public:
    TempWorkspace() {
        std::random_device random;
        do {
            root = fs::temp_directory_path() /
                ("kova-ui-b9-" + std::to_string(random()) + "-" +
                 std::to_string(Clock::now().time_since_epoch().count()));
        } while (!fs::create_directory(root));
    }
    ~TempWorkspace() {
        std::error_code error;
        fs::remove_all(root, error);
    }

    void write(const fs::path& path, std::string_view contents) {
        const auto file = root / path;
        fs::create_directories(file.parent_path());
        {
            std::ofstream stream(file, std::ios::binary);
            stream << contents;
            check(bool(stream), "failed to write benchmark workspace");
        }
        fs::last_write_time(file, stamp += std::chrono::seconds(2));
    }

    std::string source(std::string_view package, std::string_view padding,
                       std::string_view text) const {
        return "package " + std::string(package) +
            "\nimport x.ui\n"
            "@pure @no_suspend fn card_style() -> Style { return Style { padding: Edges.all(" +
            std::string(padding) + ") } }\n"
            "@x.ui.view pub fn card() -> UiNode { return Text(TextProps { style: card_style(), "
            "text: Rx.const(\"" + std::string(text) + "\") }) }\n"
            "fn update() -> i32 { return 0 }\n";
    }

    fs::path root;
    fs::file_time_type stamp = fs::file_time_type::clock::now();
};

std::string_view after(std::string_view source, std::string_view prefix) {
    const auto offset = source.find(prefix);
    check(offset != source.npos, "benchmark source edit is missing a field");
    return source.substr(offset + prefix.size());
}

ViewHirUnit lower_card(std::string_view package, std::string_view source) {
    using kova::ui_tool::detail::quote;
    const auto padding = after(source, "padding: Edges.all(");
    uint32_t result = 0;
    const auto parsed = std::from_chars(padding.data(), padding.data() + padding.size(), result);
    check(parsed.ec == std::errc{} && parsed.ptr != padding.data() + padding.size() &&
              *parsed.ptr == ')', "benchmark source padding is invalid");
    const auto text = after(source, "text: Rx.const(\"");

    // Minimal kova.analysis.v1 fixture for the card, with the edited literals
    // substituted at save time. Use the same ViewHIR lowerer as kova-ui dev.
    const auto document = R"json({
        "schema":"kova.analysis.v1","pointer_bytes":8,"byte_order":"little",
        "sources":[{"id":1,"from_bundled":true}],
        "structs":[{"type_ref":"struct:Style","qualified_name":"x.ui.Style"}],
        "enums":[{"type_ref":"enum:ColorToken","qualified_name":"x.ui.ColorToken"}],
        "symbols":[
            {"link_name":"Text","name":"Text","package":"x.ui","span":{"source_id":1}},
            {"link_name":"$impl.Rx.const$str$","package":"x.ui"},
            {"link_name":"card_style","return_type_ref":"struct:Style",
             "effects":{"is_pure":true,"no_suspend":true},
             "kir_body":[["FN","card_style","struct:Style"],["RET",
                ["struct","Style","padding=",["call","$method.Edges.all",
                    ["scalar","i32",)json" + quote(std::to_string(result)) + R"json(]]]]]}
        ],
        "functions":[{"name":"card","link_name":"card","package":)json" + quote(package) + R"json(,
            "file":"card.kova","pub":true,"return_type_ref":"struct:UiNode",
            "annotations":[{"name":"x.ui.view","qualified_name":"x.ui.view"}],
            "kir_body":[["FN","card","struct:UiNode"],["RET",["call","Text",
                ["struct","TextProps","style=",["call","card_style"],
                 "color=",["enum","ColorToken","FgPrimary","1"],
                 "font=",["enum","FontToken","Body","0"],
                 "text=",["call","$impl.Rx.const$str$",["str",)json" +
                    quote(quote(text.substr(0, text.find('"')))) + R"json(]]]]]]}]
    })json";
    auto lowered = kova::ui_tool::lower_analysis_json(document, {.emit_view_hir_jsonl = false});
    if (!lowered.ok()) throw std::runtime_error(lowered.diagnostics.front().message);
    check(lowered.views.size() == 1, "benchmark card did not lower to one view");
    return std::move(lowered.views.front());
}

struct RefreshResult {
    Summary timings;
    size_t packages = 0;
    size_t views_rebuilt = 0;
    size_t cache_hits = 0;
    size_t dirty_views = 0;
};

RefreshResult benchmark_fast_refresh(const Options& options) {
    TempWorkspace workspace;
    std::vector<DevPackageRoot> roots;
    std::vector<ViewHirUnit> units;
    roots.reserve(options.packages);
    units.reserve(options.packages);
    for (size_t i = 0; i < options.packages; ++i) {
        const auto package = "ui.pkg" + std::to_string(i);
        roots.push_back({fs::path("packages") / ("pkg" + std::to_string(i)),
                         {package, package + ".cgu"}});
        const auto source = workspace.source(package, "8", "package " + std::to_string(i));
        units.push_back(lower_card(package, source));
        workspace.write(roots.back().root / "card.kova", source);
    }
    auto& parent = units.front();
    if (units.size() > 1) parent.templates.front().nodes.front().primitive = PrimitiveKind::View;
    for (size_t i = 1; i < units.size(); ++i)
        import_child(parent, units[i], static_cast<uint32_t>(i + 1));

    for (size_t i = 0; i < units.size(); ++i) {
        const auto& package_root = roots[i].root;
        workspace.write(package_root / "card.view_hir.json",
                        serialize_view_hir_json(units[i]));
    }

    const auto leaf_file = roots.back().root / "card.kova";
    const auto leaf_target = roots.back().target;
    DevPatchOptions patch_options;
    patch_options.lower_views = [&](const WorkspaceEdit& edit) {
        check(edit.path == leaf_file && edit.target == leaf_target && edit.contents.has_value(),
              "fast refresh routed the wrong edit");
        check(edit.dirty_functions == std::vector<std::string>{"card", "card_style"},
              "fast refresh did not identify edited functions");
        return std::vector<DevViewInput>{{
            lower_card(edit.target.package, *edit.contents), edit.target,
        }};
    };

    DevPatchEngine engine(WorkspaceWatcher(workspace.root, roots), std::move(patch_options));
    engine.initialize();
    std::vector<std::shared_ptr<const DevCachedView>> cached;
    cached.reserve(units.size());
    for (const auto& unit : units) {
        const auto view = engine.cached_view(unit.view_id);
        check(bool(view), "fast refresh initialization missed a package");
        cached.push_back(view);
    }
    check(!engine.refresh().path, "warm fast refresh scan unexpectedly found a change");

    const auto save_and_refresh = [&](size_t iteration, bool measured, std::vector<double>& samples) {
        const auto padding = std::to_string(10 + iteration % 100);
        const auto text = "edited card " + std::to_string(1000 + iteration);
        workspace.write(leaf_file,
                        workspace.source(units.back().module, padding, text));
        const auto start = Clock::now();
        const auto refresh = engine.refresh();
        const auto end = Clock::now();
        if (measured)
            samples.push_back(std::chrono::duration<double, std::milli>(end - start).count());
        check(refresh.path == DevRefreshPath::Path0, "fast refresh did not publish Path 0");
        check(refresh.affected_targets.empty(), "Path 0 requested a downstream compile");
        check(refresh.stats.llvm_invocations == 0 && refresh.stats.lld_invocations == 0,
              "Path 0 invoked the native compiler");
        check(refresh.stats.views_rebuilt == 1 &&
                  refresh.stats.view_cache_hits == options.packages - 1,
              "Path 0 rebuilt the wrong view set");
        check(refresh.patch && refresh.patch->dirty_views.size() == 1,
              "Path 0 did not publish one dirty view");
        const auto& output = refresh.patch->dirty_views.front().output;
        check(output->ssr_html.find(text) != output->ssr_html.npos,
              "Path 0 did not publish the edited HTML");
        check(output->atomic_css.find("padding:" + padding + "px") != output->atomic_css.npos,
              "Path 0 did not publish the edited CSS");
        cached.back() = output;
        for (size_t i = 0; i + 1 < cached.size(); ++i)
            check(engine.cached_view(units[i].view_id) == cached[i],
                  "Path 0 invalidated an unrelated package cache");
        check(engine.cached_view(units.back().view_id) == output,
              "Path 0 did not commit the leaf cache");
        return refresh;
    };

    std::vector<double> warmup_samples;
    for (size_t i = 0; i < options.refresh_warmup; ++i)
        save_and_refresh(i, false, warmup_samples);
    std::vector<double> samples;
    samples.reserve(options.refresh_iterations);
    const auto total_start = Clock::now();
    DevRefreshResult last;
    for (size_t i = 0; i < options.refresh_iterations; ++i)
        last = save_and_refresh(options.refresh_warmup + i, true, samples);
    const auto total_seconds = std::chrono::duration<double>(Clock::now() - total_start).count();
    return {
        .timings = summarize(std::move(samples), total_seconds, 1.0),
        .packages = options.packages,
        .views_rebuilt = last.stats.views_rebuilt,
        .cache_hits = last.stats.view_cache_hits,
        .dirty_views = last.patch ? last.patch->dirty_views.size() : 0,
    };
}

void print_json(const Options& options, const SsrResult& ssr, const RefreshResult& refresh) {
    const bool budget_pass = ssr.timings.p95 <= options.ssr_p95_budget_us &&
        refresh.timings.p95 <= options.refresh_p95_budget_ms;
    std::cout << std::fixed << std::setprecision(4)
              << "{\"schema\":\"kova.ui.bench.b9.v1\""
              << ",\"ssr\":{\"nodes\":" << ssr.nodes
              << ",\"iterations\":" << options.ssr_iterations
              << ",\"warmup\":" << options.ssr_warmup
              << ",\"output_bytes\":" << ssr.output_bytes
              << ",\"throughput_renders_per_second\":" << ssr.timings.throughput
              << ",\"p50_us\":" << ssr.timings.p50
              << ",\"p95_us\":" << ssr.timings.p95
              << ",\"max_us\":" << ssr.timings.maximum << '}'
              << ",\"fast_refresh\":{\"packages\":" << refresh.packages
              << ",\"path\":\"Path0\""
              << ",\"lowering\":\"lower_analysis_json\""
              << ",\"iterations\":" << options.refresh_iterations
              << ",\"warmup\":" << options.refresh_warmup
              << ",\"views_rebuilt\":" << refresh.views_rebuilt
              << ",\"cache_hits\":" << refresh.cache_hits
              << ",\"dirty_views\":" << refresh.dirty_views
              << ",\"throughput_refreshes_per_second\":" << refresh.timings.throughput
              << ",\"p50_ms\":" << refresh.timings.p50
              << ",\"p95_ms\":" << refresh.timings.p95
              << ",\"max_ms\":" << refresh.timings.maximum << '}'
              << ",\"budgets\":{\"ssr_p95_us\":" << options.ssr_p95_budget_us
              << ",\"refresh_p95_ms\":" << options.refresh_p95_budget_ms << '}'
              << ",\"pass\":" << (budget_pass ? "true" : "false")
              << "}\n";
}

void print_text(const Options& options, const SsrResult& ssr, const RefreshResult& refresh) {
    const bool budget_pass = ssr.timings.p95 <= options.ssr_p95_budget_us &&
        refresh.timings.p95 <= options.refresh_p95_budget_ms;
    std::cout << std::fixed << std::setprecision(3)
              << "B9 SSR: " << ssr.nodes << " dynamic nodes, " << ssr.output_bytes
              << " bytes, " << ssr.timings.throughput << " renders/s, P50 "
              << ssr.timings.p50 << " us, P95 " << ssr.timings.p95 << " us, max "
              << ssr.timings.maximum << " us\n"
              << "B9 fast refresh: " << refresh.packages << " packages Path 0 (ViewHIR lowering), "
              << refresh.timings.throughput << " refreshes/s, P50 " << refresh.timings.p50
              << " ms, P95 " << refresh.timings.p95 << " ms, max " << refresh.timings.maximum
              << " ms, rebuilt " << refresh.views_rebuilt << ", cache hits "
              << refresh.cache_hits << "\n"
              << "budgets: SSR P95 <= " << options.ssr_p95_budget_us
              << " us, refresh P95 <= " << options.refresh_p95_budget_ms << " ms: "
              << (budget_pass ? "PASS" : "FAIL") << '\n';
}

} // namespace

int main(int argc, char** argv) {
    try {
        const auto options = parse_options(argc, argv);
        const auto ssr = benchmark_ssr(options);
        const auto refresh = benchmark_fast_refresh(options);
        if (options.json) print_json(options, ssr, refresh);
        else print_text(options, ssr, refresh);
        const bool budget_pass = ssr.timings.p95 <= options.ssr_p95_budget_us &&
            refresh.timings.p95 <= options.refresh_p95_budget_ms;
        return options.enforce_budget && !budget_pass ? 1 : 0;
    } catch (const std::exception& error) {
        std::cerr << "kova-ui-b9-bench: " << error.what() << '\n';
        return 2;
    }
}
