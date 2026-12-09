#pragma once

#include "kova/ui_host/gtk4_host.hpp"

namespace kova::ui_host::detail {

ui::AgentDecision confirm_native_approval(Gtk4NativeHost& host, std::string_view prompt,
                                          ui::AgentHost::Time deadline, std::stop_token cancel);

} // namespace kova::ui_host::detail
