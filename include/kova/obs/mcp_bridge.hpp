#pragma once

#include <functional>
#include <iosfwd>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace kova::ui { class AgentBridge; }

namespace kova::obs {

// One adapter per local client. The embedding host authenticates its transport
// and checks the connection lease through authorize on each request.
class McpBridge {
public:
    using Authorize = std::function<bool(std::string_view operation)>;

    McpBridge(ui::AgentBridge& agent, Authorize authorize);

    // Process one request or notification at a time. Notifications have no reply.
    [[nodiscard]] std::optional<std::string> handle(std::string_view message, std::stop_token cancel = {});
    // For hosts that expose the adapter over a local newline-delimited stream.
    void serve(std::istream& in, std::ostream& out, std::stop_token cancel = {});

private:
    ui::AgentBridge& agent_;
    Authorize authorize_;
    enum class Session { New, AwaitingInitialized, Ready } session_ = Session::New;
};

} // namespace kova::obs
