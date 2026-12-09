#pragma once

#include "kova_client.hpp"

#include "view_hir_lowerer.hpp"

namespace kova::ui_tool {

int run_check(const KovaClient& client, const Arguments& args);
int run_build(const KovaClient& client, const Arguments& args, const std::filesystem::path& tool_directory);
std::filesystem::path resume_loader();
std::filesystem::path shader_loader();

} // namespace kova::ui_tool
