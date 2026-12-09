#pragma once

#include "types.hpp"

#include <filesystem>

namespace kova::ui_tool {

LowerResult lower_analysis_json(std::string_view analysis_json, const LowerOptions& opts = {});
LowerResult lower_analysis_file(const std::filesystem::path& analysis_path, const LowerOptions& opts = {});
std::vector<Diagnostic> check_ui_shader_uniforms(
    std::string_view analysis_json, std::span<const int64_t> verified_ui_sources = {});

} // namespace kova::ui_tool
