#pragma once

#include "kova_client.hpp"
#include "kova/view_backend/view_hir.hpp"

namespace kova::ui_tool {

struct LoadedViews {
    struct Record {
        view_backend::ViewHirUnit unit;
        std::string bytes;
    };
    std::vector<Record> records;
    std::map<uint64_t, size_t> by_id;
    size_t root = 0;

    [[nodiscard]] const view_backend::ViewHirUnit* find(uint64_t id) const;
    [[nodiscard]] const Record& entry() const { return records.at(root); }
};

LoadedViews parse_views(std::string_view contents);
int run_sim(const Arguments& args);
int run_workbench_trace(std::string_view scenario);

} // namespace kova::ui_tool
