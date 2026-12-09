#pragma once

#include "types.hpp"

#include <filesystem>

namespace kova::ui_tool {

std::vector<Diagnostic> check_ui_policy(const sema::Json& analysis_doc);
std::vector<Diagnostic> check_ui_shaders(std::string_view analysis_json,
                                         const std::filesystem::path& entry);

} // namespace kova::ui_tool
