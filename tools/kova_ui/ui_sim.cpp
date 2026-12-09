#include "ui_sim.hpp"

#if KOVA_HAS_UI_SIM
#include "kova/common/json.hpp"
#include "kova/ui/sim_window.hpp"
#include <algorithm>
#include <charconv>
#include <deque>
#include <functional>
#include <locale>
#include <map>
#include <memory>
#include <set>
#endif

#include <iostream>
#include <optional>

namespace kova::ui_tool {

#if KOVA_HAS_UI_SIM
const view_backend::ViewHirUnit* LoadedViews::find(uint64_t id) const {
    const auto found = by_id.find(id);
    return found == by_id.end() ? nullptr : &records[found->second].unit;
}

LoadedViews parse_views(std::string_view contents) {
    LoadedViews loaded;
    auto remaining = contents;
    bool first_record = true;
    while (!remaining.empty()) {
        const auto newline = remaining.find('\n');
        const auto record = remaining.substr(0, newline);
        remaining.remove_prefix(newline == remaining.npos ? remaining.size() : newline + 1);
        if (record.find_first_not_of(" \t\r") == record.npos) continue;
        kova::common::Json document;
        try {
            document = kova::common::JsonReader(record).read();
        } catch (const std::runtime_error&) {
            if (!first_record || remaining.empty()) throw;
            // A standalone ViewHIR document can be formatted across lines.
            auto unit = view_backend::parse_view_hir_json(contents);
            loaded.records.push_back({std::move(unit), std::string(contents)});
            remaining = {};
            first_record = false;
            continue;
        }
        if (document.at("schema").text() != "kova.ui_state_schemas.v1")
            loaded.records.push_back({view_backend::parse_view_hir_json(record), std::string(record)});
        first_record = false;
    }
    if (loaded.records.empty()) throw std::runtime_error("input contains no ViewHIR records");
    std::set<uint64_t> child_ids;
    for (size_t i = 0; i < loaded.records.size(); ++i) {
        const auto& unit = loaded.records[i].unit;
        if (!loaded.by_id.emplace(unit.view_id, i).second)
            throw std::runtime_error("duplicate ViewHIR unit " + std::to_string(unit.view_id));
        for (const auto& child : unit.child_imports) child_ids.insert(child.child_view_id);
    }
    // Run the first top-level view in the file's order.
    const auto root = std::ranges::find_if(loaded.records, [&](const auto& record) {
        return !child_ids.contains(record.unit.view_id);
    });
    if (root == loaded.records.end()) throw std::runtime_error("input contains no root ViewHIR unit");
    loaded.root = static_cast<size_t>(root - loaded.records.begin());
    return loaded;
}
#endif

int run_sim(const Arguments& args) {
    constexpr auto usage =
        "usage: kova-ui sim --target=tui <unit> [--headless] [--size=COLSxROWS] [--events=FILE]\n"
        "       kova-ui sim --trace <view.hir.json-or-jsonl>\n"
        "       kova-ui sim --trace --workbench <data-table|diff-view>\n"
        "       kova-ui sim --agent <view.hir.json-or-jsonl> --sidecar <manifest.json>\n"
        "                     [--advance <ms>] [--settle <ms>]\n"
        "                     <--snapshot|--query <json>|--act <json>|--observe [id]|\n"
        "                      --history|--undo-agent|--clock|--trace-json>...\n";
    if (args.size() == 1 && (args[0] == "--help" || args[0] == "-h")) {
        std::cout << usage;
        return 0;
    }
#if KOVA_HAS_UI_SIM
    if (args.size() == 3 && args[0] == "--trace" && args[1] == "--workbench") {
#if KOVA_HAS_UI_WORKBENCH
        return run_workbench_trace(args[2]);
#else
        std::cerr << "kova-ui sim --workbench requires KOVA_UI_BUILD_WORKBENCH=ON\n";
        return 2;
#endif
    }
    const auto mount_trace = [](ui::SimWindow& sim, const LoadedViews& loaded) {
        ui::HirHostBindings host;
        host.resolve_child = [&](const view_backend::ChildViewImport& child) {
            return loaded.find(child.child_view_id);
        };
        sim.mount_view_hir(loaded.entry().unit, std::move(host));
    };

    class SimAgentHost {
    public:
        using Slot = std::pair<uint32_t, uint32_t>;

        SimAgentHost(ui::SimWindow& sim, const view_backend::ViewHirUnit& view,
                     std::span<const view_backend::AgentSchemaNode> descriptors)
            : sim_(sim), view_(view) {
            for (const auto& descriptor : descriptors) {
                auto node = std::make_unique<Node>(Node{descriptor, initial_state(descriptor)});
                slots_.emplace(Slot{descriptor.descriptor.template_id,
                                    descriptor.descriptor.structural_slot_id}, node.get());
                nodes_.push_back(std::move(node));
            }
        }

        void mount_all() {
            if (!view_.templates.empty()) {
                std::set<uint32_t> visited;
                mount_template(view_.templates.front().template_id, {}, visited);
            }
            for (const auto& node : nodes_) {
                const auto slot = Slot{node->schema.descriptor.template_id,
                                       node->schema.descriptor.structural_slot_id};
                if (mounted_.contains(slot)) continue;
                (void)mount_slot(slot, {});
            }
        }

    private:
        struct Node {
            view_backend::AgentSchemaNode schema;
            ui::AgentState state;
        };

        static std::optional<view_backend::CodecId> value_codec(
            const view_backend::AgentSchemaNode& schema) {
            for (const auto& action : schema.descriptor.actions)
                if (action.name == "set_value" && action.args.size() == 1) return action.args.front();
            switch (schema.descriptor.value_domain.kind) {
                case view_backend::AgentDomainKind::Bool: return view_backend::CodecId::Bool;
                case view_backend::AgentDomainKind::Text: return view_backend::CodecId::GermanString24;
                default: return {};
            }
        }

        static std::optional<view_backend::Literal> initial_value(
            const view_backend::AgentSchemaNode& schema) {
            const auto& domain = schema.descriptor.value_domain;
            const auto codec = value_codec(schema);
            if (domain.kind == view_backend::AgentDomainKind::Bool)
                return view_backend::Literal{view_backend::CodecId::Bool, 0, {}};
            if (domain.kind == view_backend::AgentDomainKind::Text)
                return view_backend::Literal{view_backend::CodecId::GermanString24, 0, {}};
            if (domain.kind != view_backend::AgentDomainKind::ClosedItems || domain.items.empty())
                return {};
            return std::visit([&](const auto& value) -> std::optional<view_backend::Literal> {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, std::string>)
                    return view_backend::Literal{view_backend::CodecId::GermanString24, 0, value};
                else if constexpr (std::is_same_v<T, bool>)
                    return view_backend::Literal{view_backend::CodecId::Bool, value, {}};
                else
                    return view_backend::Literal{codec.value_or(view_backend::CodecId::I64),
                                                 static_cast<uint64_t>(value), {}};
            }, domain.items.front().value);
        }

        static ui::AgentState initial_state(const view_backend::AgentSchemaNode& schema) {
            ui::AgentState state;
            state.value = initial_value(schema);
            if ((schema.descriptor.agent_flags & view_backend::FLAG_REVEALS_CHILDREN) != 0)
                state.is_open = false;
            return state;
        }

        ui::AgentDispatch dispatch(Node& node, const ui::AgentInvocation& call) {
            if (call.expected_version != node.state.version)
                return {.committed = false, .error = "version changed"};
            ++node.state.version;
            if (call.action == "set_value") {
                if (call.args.empty()) return {.committed = false, .error = "missing value"};
                node.state.value = call.args.front();
                node.state.is_set = true;
            } else if (call.action == "clear") {
                node.state.value.reset();
                node.state.is_set = false;
            } else if (call.action == "open") {
                node.state.is_open = true;
            } else if (call.action == "restore") {
                return {.committed = false, .error = "no keyed items in the CLI host"};
            }
            return {.committed = true};
        }

        std::function<void()> disclose(Node& node, const ui::AgentInvocation& call) {
            if (call.expected_version != node.state.version)
                throw std::invalid_argument("agent disclosure version changed");
            node.state.is_open = true;
            const auto opened_at = ++node.state.version;
            return [&node, opened_at] {
                if (node.state.is_open == true && node.state.version == opened_at) {
                    node.state.is_open = false;
                    ++node.state.version;
                }
            };
        }

        ui::AgentMount mount(Node& node, std::optional<ui::AgentHandle> parent) {
            const auto& descriptor = node.schema.descriptor;
            const auto codec = value_codec(node.schema);
            const auto boolean_default = codec == view_backend::CodecId::Bool
                ? std::optional<bool>{false} : std::nullopt;
            return {
                .template_id = descriptor.template_id,
                .structural_slot_id = descriptor.structural_slot_id,
                .parent = parent,
                .key = {},
                .read = [&node] { return node.state; },
                .default_boolean = boolean_default,
                .value_codec = codec,
                .dispatch = [this, &node](const ui::AgentInvocation& call, std::stop_token) {
                    return dispatch(node, call);
                },
                .disclose = [this, &node](const ui::AgentInvocation& call) {
                    return disclose(node, call);
                },
            };
        }

        std::optional<ui::AgentHandle> mount_slot(Slot slot, std::optional<ui::AgentHandle> parent) {
            const auto found = slots_.find(slot);
            if (found == slots_.end() || mounted_.contains(slot)) return {};
            mounted_.insert(slot);
            return sim_.mount_agent(mount(*found->second, parent));
        }

        void mount_node(uint32_t template_id, size_t index, std::optional<ui::AgentHandle> parent,
                        std::vector<bool>& visited, std::set<uint32_t>& templates) {
            const auto* view = template_for(template_id);
            if (!view || index >= view->nodes.size() || visited[index]) return;
            visited[index] = true;
            const auto& node = view->nodes[index];
            auto current = parent;
            if (const auto mounted = mount_slot({template_id, node.structural_slot_id}, parent))
                current = *mounted;
            for (const auto& child : node.children) {
                if (child.kind == view_backend::ChildKind::Node) {
                    mount_node(template_id, child.index, current, visited, templates);
                } else if (child.kind == view_backend::ChildKind::Each ||
                           child.kind == view_backend::ChildKind::When) {
                    mount_template(child.index, current, templates);
                }
            }
        }

        void mount_template(uint32_t template_id, std::optional<ui::AgentHandle> parent,
                            std::set<uint32_t>& templates) {
            if (!templates.insert(template_id).second) return;
            const auto* view = template_for(template_id);
            if (!view) return;
            std::vector<bool> has_parent(view->nodes.size());
            for (const auto& node : view->nodes)
                for (const auto& child : node.children)
                    if (child.kind == view_backend::ChildKind::Node && child.index < has_parent.size())
                        has_parent[child.index] = true;
            std::vector<bool> visited(view->nodes.size());
            for (size_t i = 0; i < view->nodes.size(); ++i)
                if (!has_parent[i]) mount_node(template_id, i, parent, visited, templates);
        }

        const view_backend::ViewTemplate* template_for(uint32_t id) const {
            const auto found = std::ranges::find(view_.templates, id, &view_backend::ViewTemplate::template_id);
            return found == view_.templates.end() ? nullptr : &*found;
        }

        ui::SimWindow& sim_;
        const view_backend::ViewHirUnit& view_;
        std::deque<std::unique_ptr<Node>> nodes_;
        std::map<Slot, Node*> slots_;
        std::set<Slot> mounted_;
    };

    if (args.size() == 2 && args[0] == "--trace") {
        const auto loaded = parse_views(read_file(args[1]));
        ui::SimWindow sim({1280, 800});
        mount_trace(sim, loaded);
        std::cout.imbue(std::locale::classic());
        ui::write_trace(std::cout, sim);
        return 0;
    }

    if (args.empty() || args[0] != "--agent") {
        std::cerr << usage;
        return 2;
    }

    std::optional<std::string> view_path, sidecar_path;
    enum class Command { None, Snapshot, Query, Act, Observe, History, UndoAgent, Clock, Trace };
    struct Invocation {
        Command command;
        std::string request;
        uint64_t observe_after = 0;
    };
    std::vector<Invocation> commands;
    std::optional<uint64_t> advance_ms, settle_ms;
    const auto parse_ms = [](std::string_view text) {
        uint64_t value = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
            throw std::invalid_argument("invalid simulator duration");
        return value;
    };
    for (size_t i = 0; i < args.size(); ++i) {
        const auto& arg = args[i];
        const auto value = [&](std::string_view option) -> const std::string& {
            if (++i == args.size()) throw std::invalid_argument("missing value for " + std::string(option));
            return args[i];
        };
        if (arg == "--agent") {
            if (view_path) throw std::invalid_argument("duplicate --agent");
            view_path = value(arg);
        } else if (arg == "--sidecar") {
            if (sidecar_path) throw std::invalid_argument("duplicate --sidecar");
            sidecar_path = value(arg);
        } else if (arg == "--advance") {
            advance_ms = parse_ms(value(arg));
        } else if (arg == "--settle") {
            settle_ms = parse_ms(value(arg));
        } else if (arg == "--snapshot") {
            commands.push_back({Command::Snapshot, {}});
        } else if (arg == "--query" || arg == "--act") {
            commands.push_back({arg == "--query" ? Command::Query : Command::Act, value(arg)});
        } else if (arg == "--observe") {
            Invocation next{Command::Observe, {}};
            if (i + 1 < args.size() && !args[i + 1].starts_with("--"))
                next.observe_after = parse_ms(value(arg));
            commands.push_back(std::move(next));
        } else if (arg == "--history") {
            commands.push_back({Command::History, {}});
        } else if (arg == "--undo-agent") {
            commands.push_back({Command::UndoAgent, {}});
        } else if (arg == "--clock") {
            commands.push_back({Command::Clock, {}});
        } else if (arg == "--trace-json") {
            commands.push_back({Command::Trace, {}});
        } else {
            throw std::invalid_argument("unknown sim option '" + arg + "'");
        }
    }
    if (!view_path || !sidecar_path || commands.empty())
        throw std::invalid_argument("sim --agent requires a view, sidecar, and at least one command");

    const auto loaded = parse_views(read_file(*view_path));
    ui::SimWindow sim({1280, 800});
    const auto sidecar = read_file(*sidecar_path);
    const auto verified = view_backend::read_agent_sidecar(loaded.entry().bytes, sidecar);
    SimAgentHost mounts(sim, loaded.entry().unit, verified.nodes);
    ui::AgentHost host;
    host.allow = [](const ui::AgentInvocation&, std::string_view, ui::AgentHost::Time,
                    std::stop_token) { return ui::AgentDecision::Allow; };
    sim.attach_agent(loaded.entry().bytes, sidecar, std::move(host));
    mounts.mount_all();
    if (advance_ms) sim.clock().advance(*advance_ms);
    if (settle_ms) (void)sim.clock().settle(*settle_ms);

    for (const auto& command : commands) {
        switch (command.command) {
        case Command::Snapshot: std::cout << sim.snapshot() << '\n'; break;
        case Command::Query: std::cout << sim.query(command.request) << '\n'; break;
        case Command::Act: std::cout << sim.act(command.request) << '\n'; break;
        case Command::Observe: std::cout << sim.observe(command.observe_after) << '\n'; break;
        case Command::History: std::cout << sim.history() << '\n'; break;
        case Command::UndoAgent: std::cout << sim.undo_source(ui::UndoSource::Agent) << '\n'; break;
        case Command::Clock:
            std::cout << "{\"now_ms\":" << sim.clock().now_ms() << ",\"quiescent\":"
                      << (sim.clock().is_quiescent() ? "true" : "false") << "}\n";
            break;
        case Command::Trace:
            mount_trace(sim, loaded);
            std::cout << sim.trace_json() << '\n';
            break;
        case Command::None: break;
        }
    }
    return 0;
#else
    std::cerr << "kova-ui sim requires KOVA_ENABLE_UI_SIM=ON\n";
    return 2;
#endif
}

} // namespace kova::ui_tool
