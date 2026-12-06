#include "ui_dev.hpp"

#include "ssr_initial_state.hpp"
#include "ui_build.hpp"
#include "kova/common/sha256.hpp"
#include "kova/dev/dev_daemon.hpp"
#include "kova/sema/json.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <exception>
#include <iostream>
#include <set>
#include <thread>

namespace kova::ui_tool {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view preview_filter = "x.ui.view,x.ui.state";

volatile std::sig_atomic_t stop_requested = 0;

void request_stop(int) { stop_requested = 1; }

struct SignalHandlers {
    using Handler = void (*)(int);
    Handler interrupt = std::signal(SIGINT, request_stop);
    Handler terminate = std::signal(SIGTERM, request_stop);
    ~SignalHandlers() {
        if (interrupt != SIG_ERR) std::signal(SIGINT, interrupt);
        if (terminate != SIG_ERR) std::signal(SIGTERM, terminate);
    }
};

std::vector<dev::DevViewInput> lower_views(const KovaClient& client, KovaAnalysisWorker& worker,
                                          const std::set<fs::path>& entries,
                                          const fs::path& analysis, const dev::DevCompileTarget& target,
                                          std::span<const fs::path> ui_library_roots,
                                          const SourceOverlays& overlays = {},
                                          const std::vector<fs::path>& changed = {},
                                          dev::WorkspaceWatcher::ResolvedViews* resolved = nullptr,
                                          const fs::path& workspace = {}) {
    std::map<uint64_t, dev::DevViewInput> views;
    for (const auto& entry : entries) {
        const auto checked = worker.check(entry, analysis, preview_filter, overlays, changed, true);
        if (checked.status != 0) {
            throw std::runtime_error("could not analyze " + entry.string() + "\n" + checked.err + checked.out);
        }
        const auto document = read_file(analysis);
        const auto verified = client.verified_ui_sources(entry, document);
        LowerOptions options;
        options.emit_view_hir_jsonl = false;
        options.verify_bundled_source = [&](const auto& source) {
            return client.verify_bundled_ui_source(entry, source);
        };
        options.legacy_bare_views = checked.legacy_bare_views;
        options.verified_ui_sources = verified;
        if (checked.legacy_bundled_sources) options.legacy_bundled_sources = *checked.legacy_bundled_sources;
        options.trusted_ui_sources = checked.trusted_ui_sources;
        options.entry = entry;
        options.ui_library_roots = ui_library_roots;
        auto lowered = lower_analysis_json(document, options);
        if (!lowered.ok()) {
            std::string message = "could not lower ViewHIR for " + entry.string();
            for (const auto& diagnostic : lowered.diagnostics)
                message += "\n" + diagnostic.code + ": " + diagnostic.message;
            throw std::runtime_error(message);
        }
        if (resolved && !lowered.bare_view_functions.empty()) {
            const auto directory = fs::is_directory(entry) ? entry : entry.parent_path();
            for (auto& [file, name] : lowered.bare_view_functions) {
                if (file.empty()) continue;
                const auto path = fs::weakly_canonical(directory / file).lexically_relative(workspace);
                if (!path.empty()) (*resolved)[path].insert(std::move(name));
            }
        }
        for (auto& unit : lowered.views) {
            const auto id = unit.view_id;
            dev::DevViewInput input{std::move(unit), target};
            if (auto values = lowered.initial_values.find(id); values != lowered.initial_values.end()) {
                auto initial = std::make_shared<SsrInitialState>(input.unit, std::move(values->second));
                input.ssr_data_digest = initial->digest();
                input.ssr_context = [initial = std::move(initial)] { return initial->context(); };
            }
            views.try_emplace(id, std::move(input));
        }
    }
    std::vector<dev::DevViewInput> result;
    result.reserve(views.size());
    for (auto& [id, input] : views) result.push_back(std::move(input));
    return result;
}

fs::path project_entry(const KovaClient& client, const fs::path& workspace,
                       const fs::path& analysis, const std::vector<dev::WorkspaceEdit>& edits) {
    if (!fs::is_regular_file(workspace / "build.kova")) {
        for (const auto* entry : {"src/main.kova", "src/lib.kova"}) {
            if (fs::is_regular_file(workspace / entry)) return fs::canonical(workspace / entry);
        }
        return workspace;
    }

    // A build script can choose a nonstandard entry. Ask kova to resolve it,
    // then locate the entry by the filename and digest in the analysis export.
    const auto checked = client.check(workspace, analysis, {}, preview_filter);
    if (checked.status != 0 || !fs::is_regular_file(analysis)) return workspace;
    const auto bytes = read_file(analysis);
    const auto document = sema::JsonReader(bytes).read();
    const auto& sources = document.at("sources").items();
    if (sources.empty()) return workspace;
    const fs::path leaf = sources.front().at("path").text();
    const auto digest = sources.front().at("content_sha256").text();
    fs::path entry;
    for (const auto& edit : edits) {
        if (edit.path.filename() != leaf || !edit.contents || common::sha256_hex(*edit.contents) != digest)
            continue;
        if (!entry.empty()) return workspace;
        entry = fs::canonical(workspace / edit.path);
    }
    return entry.empty() ? workspace : entry;
}

int run_preview(const KovaClient& client, const fs::path& root, uint16_t port, bool agent_stream, bool once) {
    if (!fs::is_directory(root)) throw std::invalid_argument("dev workspace must be a directory");
    stop_requested = 0;
    const SignalHandlers signals;
    const auto workspace = fs::canonical(root);
    const auto ui_library_roots = client.ui_library_roots();
    const dev::DevCompileTarget target{
        workspace.filename().empty() ? "workspace" : workspace.filename().string(), "main"};
    dev::WorkspaceWatcher watcher(workspace, {{".", target}});
    const ScratchDirectory scratch;
    const auto analysis = scratch.path() / "analysis.json";
    const bool project = fs::is_regular_file(workspace / "kova.mod");
    std::set<fs::path> entries;
    std::optional<KovaAnalysisWorker> worker;
    std::vector<dev::DevViewInput> initial_views;
    auto edits = watcher.scan();
    for (;;) {
        if (stop_requested) return 0;
        worker.emplace(client);
        entries.clear();
        dev::WorkspaceWatcher::ResolvedViews resolved;
        std::exception_ptr error;
        try {
            if (project) entries.insert(project_entry(client, workspace, analysis, edits));
            else {
                for (const auto& edit : edits) {
                    if (edit.path.extension() == ".kova") entries.insert(workspace / edit.path);
                }
            }
            const bool has_artifacts = std::ranges::any_of(edits, [](const auto& edit) {
                return edit.kind == dev::WorkspaceEditKind::ViewHir;
            });
            initial_views = has_artifacts ? std::vector<dev::DevViewInput>{}
                : lower_views(client, *worker, entries, analysis, target, ui_library_roots, {}, {}, &resolved,
                              workspace);
        } catch (const std::runtime_error&) {
            error = std::current_exception();
        }

        // One-shot analysis can read from disk. Verify its inputs stayed stable
        // and leave this scan pending for initialize() to accept.
        const auto& observed = watcher.scan();
        if (!std::ranges::equal(edits, observed, [](const auto& before, const auto& after) {
            return before.path == after.path && before.contents == after.contents;
        })) {
            edits = observed;
            continue;
        }
        if (error) std::rethrow_exception(error);
        watcher.set_resolved_views(std::move(resolved));
        break;
    }

    using dev::JsonValue;
    dev::AgentStreamSink stream(1);
    dev::DevIsolationController isolation(0, stream);
    dev::DevPatchOptions options;
    if (agent_stream) options.isolation = &isolation;
    options.lower_views = [&](const dev::WorkspaceEdit& edit) {
        const auto path = fs::weakly_canonical(workspace / edit.path);
        auto sources = entries;
        if (!project) {
            if (edit.contents) sources.insert(path);
            else sources.erase(path);
        }
        SourceOverlays overlays;
        if (edit.contents) overlays.emplace(path.string(), *edit.contents);
        return lower_views(client, *worker, sources, analysis, edit.target, ui_library_roots, overlays, {path});
    };

    dev::DevPatchEngine engine(std::move(watcher), std::move(options));
    engine.initialize(initial_views);
    if (stop_requested) return 0;
    dev::DevPreviewServer preview(engine, {
        .resume_module = resume_loader(),
        .shader_module = shader_loader(),
    });
    const auto bound = preview.start(port);
    if (agent_stream) {
        (void)stream.emit("dev_ready", JsonValue::object({{"port", JsonValue::integer(bound)},
            {"generation", JsonValue::integer(engine.generation())}}));
    } else {
        std::cout << "Kova preview at http://127.0.0.1:" << bound << std::endl;
    }

    std::string last_notice;
    const auto notice = [&](std::string_view event, std::string message) {
        if (message == last_notice) return;
        last_notice = std::move(message);
        if (agent_stream) (void)stream.emit(event, JsonValue::object({{"message", JsonValue::string(last_notice)}}));
        else std::cerr << last_notice << '\n';
    };
    using Clock = std::chrono::steady_clock;
    auto active_until = Clock::time_point::min();
    while (!once && !stop_requested) {
        try {
            const auto refresh = engine.refresh();
            if (refresh.path == dev::DevRefreshPath::Path0)
                active_until = Clock::now() + std::chrono::seconds(1);
            if (refresh.path == dev::DevRefreshPath::PathA_LogicHotSwap)
                notice("dev_refresh_pending", "Logic edit requires publishing a new dev host");
            else if (refresh.path == dev::DevRefreshPath::PathB_StateMigration)
                notice("dev_refresh_pending", "State layout edit requires host migration");
            else last_notice.clear();
        } catch (const std::runtime_error& error) {
            notice("dev_refresh_error", error.what());
        }
        // Poll more often during a burst of saves, while retaining the idle interval.
        const auto interval = Clock::now() < active_until ? 10 : 40;
        std::this_thread::sleep_for(std::chrono::milliseconds(interval));
    }
    preview.stop();
    return 0;
}

} // namespace

int run_dev(const KovaClient& client, const Arguments& args) {
    constexpr auto usage = "usage: kova-ui dev <dir> [--port <p>] [--agent-stream] [--once]\n";
    fs::path directory;
    std::optional<uint16_t> port;
    bool agent_stream = false, once = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--help" || arg == "-h") {
            std::cout << usage;
            return 0;
        }
        if (arg == "--agent-stream") agent_stream = true;
        else if (arg == "--once") once = true;
        else if (!port && (arg.starts_with("--port=") || (arg == "--port" && i + 1 < args.size()))) {
            const std::string_view value = arg == "--port" ? args[++i] : arg.substr(7);
            uint16_t number = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
                throw std::invalid_argument("invalid --port (expected 0 to 65535)");
            port = number;
        } else if (directory.empty() && !arg.empty() && !arg.starts_with('-')) directory = arg;
        else {
            std::cerr << usage;
            return 2;
        }
    }
    if (directory.empty()) {
        std::cerr << usage;
        return 2;
    }
    return run_preview(client, directory, port.value_or(0), agent_stream, once);
}

} // namespace kova::ui_tool
