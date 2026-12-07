#include "ui_sim.hpp"

#include "kova/ui/workbench.hpp"

#include <algorithm>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <locale>

namespace kova::ui_tool {
namespace {
using namespace kova::ui;

constexpr size_t document_lines = 120'000;

struct Budget {
    size_t frames = 0, over_budget = 0, relayout_nodes = 0, mount_ops = 0;
    double peak_ms = 0;
    void sample(const SimWindow& window) {
        ++frames;
        if (!window.frame_within_budget()) ++over_budget;
        peak_ms = std::max(peak_ms, window.frame_ms());
        mount_ops = std::max(mount_ops, window.last_commit_mount_ops());
        relayout_nodes = std::max(relayout_nodes, window.last_commit_relayout_nodes());
    }
};

class TraceTableSource : public TableDataSource {
public:
    size_t row_count() const override { return document_lines; }
    TableRowKey row_key(size_t index) const override { return index; }
    std::string cell(size_t index, size_t column) const override {
        return std::to_string(index) + ":" + std::to_string(column) + (updated ? "*" : "");
    }
    bool updated = false;
};

Budget trace_table() {
    TraceTableSource source;
    constexpr Viewport viewport{640, 432};
    SimWindow window(viewport);
    DataTable table(window, kNoNode, source, std::vector<TableColumn>(1000, {"Column", 80}), viewport);
    (void)window.commit();
    Budget budget;
    for (size_t i = 0; i < 90; ++i) {
        window.scroll_node(table.body(), i == 0 ? 30'013 : 3, i == 0 ? 1'200'007 : 106);
        budget.sample(window);
        if (i % 10 == 0) {
            (void)window.frame([&] {
                source.updated = !source.updated;
                table.refresh();
            });
            budget.sample(window);
        }
    }
    return budget;
}

Budget trace_diff() {
    std::string before, after;
    for (size_t i = 0; i < document_lines; ++i) {
        const auto prefix = "let item" + std::to_string(i) + " = ";
        before += prefix + "north + 1;\n";
        after += prefix + (i % 8 == 4 ? "south + 1;\n" : "north + 1;\n");
    }
    const DiffModel model(before, after);
    constexpr Viewport viewport{740, 400};
    SimWindow window(viewport);
    DiffView view(window, kNoNode, viewport, model);
    (void)window.commit();

    Budget budget;
    for (const auto mode : {DiffMode::Unified, DiffMode::SideBySide}) {
        (void)window.frame([&] { view.set_mode(mode); });
        budget.sample(window);
        for (size_t i = 0; i < 45; ++i) {
            const double offset = (model.row_count(mode) - 800 - 131 * i) * 20.0 + 7;
            (void)window.frame([&] { view.scroll_to(offset, i); });
            budget.sample(window);
        }
    }
    return budget;
}
} // namespace

int run_workbench_trace(std::string_view scenario) {
    Budget result;
    if (scenario == "data-table") result = trace_table();
    else if (scenario == "diff-view") result = trace_diff();
    else throw std::invalid_argument("unknown workbench trace scenario");

    std::cout.imbue(std::locale::classic());
    std::cout << "{\"workbench\":\"" << scenario
              << "\",\"source_rows\":" << document_lines
              << ",\"frames\":" << result.frames
              << ",\"over_budget_frames\":" << result.over_budget
              << ",\"frame_ms\":" << std::setprecision(10) << result.peak_ms
              << ",\"frame_budget_ms\":" << SimWindow::frame_budget_ms
              << ",\"frame_within_budget\":" << (result.over_budget == 0 ? "true" : "false")
              << ",\"peak_mount_ops\":" << result.mount_ops
              << ",\"peak_relayout_nodes\":" << result.relayout_nodes << "}\n";
    const bool shared_ci = std::getenv("CI") != nullptr || std::getenv("GITHUB_ACTIONS") != nullptr;
    const bool complexity_ok = result.relayout_nodes < 240 && result.mount_ops < 1200;
    const bool timing_ok = result.over_budget == 0 ||
        (shared_ci && result.over_budget <= 3 && result.peak_ms <= 50.0);
    return (complexity_ok && timing_ok) ? 0 : 1;
}

} // namespace kova::ui_tool
