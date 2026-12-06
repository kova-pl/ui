#pragma once

#include "kova_client.hpp"

#include <string_view>

namespace kova::ui_tool {

int run_vocab(const Arguments& args);
std::string_view vocab_text();

} // namespace kova::ui_tool
