#include "kova/ui_host/android_host.hpp"

namespace kova::ui_host {
namespace {

using HostState = AndroidNativeHost::State;

ui::AgentHost agent_options(std::weak_ptr<HostState> host, ui::AgentHost options) {
    auto allow = std::move(options.allow);
    options.allow = [host, allow = std::move(allow)](const ui::AgentInvocation& call,
                        std::string_view prompt, ui::AgentHost::Time deadline, std::stop_token cancel) {
        const auto state = host.lock();
        if (!state || state->is_human_editing()) return ui::AgentDecision::Deny;
        if (allow) return allow(call, prompt, deadline, cancel);
        return state->confirm(prompt, deadline, cancel);
    };
    auto allow_dispatch = std::move(options.allow_dispatch);
    options.allow_dispatch = [host, allow_dispatch = std::move(allow_dispatch)](
                                 const ui::AgentInvocation& call) {
        const auto state = host.lock();
        if (!state || state->is_human_editing()) return false;
        return !allow_dispatch || allow_dispatch(call);
    };
    auto dispatch_to_ui = std::move(options.dispatch_to_ui);
    options.dispatch_to_ui = [host, dispatch_to_ui = std::move(dispatch_to_ui)](
                                 const std::function<void()>& dispatch) {
        const auto state = host.lock();
        if (!state) throw std::runtime_error("Android host expired before controller entry");
        if (dispatch_to_ui) dispatch_to_ui(dispatch);
        else if (state->platform.run_on_ui) state->platform.run_on_ui(dispatch);
        else dispatch();
    };
    return options;
}

} // namespace

AndroidAgentBridge::AndroidAgentBridge(std::string_view hir, std::string_view sidecar,
                                       AndroidNativeHost* host, ui::AgentHost options)
    : host_(host ? host->state_handle() : std::weak_ptr<HostState>{}),
      bridge_(hir, sidecar, agent_options(host_, std::move(options))) {}

AndroidAgentBridge::AndroidAgentBridge(std::span<const uint8_t> kview,
                                       const view_backend::ViewHostRegistry& registry,
                                       bool sandbox_mode, std::string_view sidecar,
                                       AndroidNativeHost* host, ui::AgentHost options)
    : host_(host ? host->state_handle() : std::weak_ptr<HostState>{}),
      bridge_(kview, registry, sandbox_mode, sidecar, agent_options(host_, std::move(options))) {}

ui::AgentHandle AndroidAgentBridge::mount(ui::AgentMount mount) {
    if (!host_.expired() && mount.disclose) {
        mount.disclose = [host = host_, disclose = std::move(mount.disclose)](
                             const ui::AgentInvocation& call) {
            const auto state = host.lock();
            if (!state || state->is_human_editing()) return std::function<void()>{};
            return disclose(call);
        };
    }
    return bridge_.mount(std::move(mount));
}

bool AndroidAgentBridge::unmount(ui::AgentHandle handle) { return bridge_.unmount(handle); }
std::string AndroidAgentBridge::snapshot() { return bridge_.snapshot(); }
std::string AndroidAgentBridge::query(std::string_view request, std::stop_token cancel) {
    return bridge_.query(request, cancel);
}
std::string AndroidAgentBridge::act(std::string_view request, std::stop_token cancel) {
    return bridge_.act(request, cancel);
}

} // namespace kova::ui_host
