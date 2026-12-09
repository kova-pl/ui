#pragma once

#include "kova_client.hpp"

#include <filesystem>

namespace kova::ui_tool {

int run_verify(const Arguments& args, const std::filesystem::path& executable);

} // namespace kova::ui_tool
