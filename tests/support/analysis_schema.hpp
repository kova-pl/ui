#pragma once

#include <string_view>

namespace kova::ui_tool {

inline bool is_analysis_v1(std::string_view schema) {
    // The 0.4.x SDK still emits the original name for the same wire schema.
    return schema == "kova.analysis.v1" || schema == "keel.analysis.v1";
}

} // namespace kova::ui_tool
