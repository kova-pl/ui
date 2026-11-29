#include "gtk4_agent_bridge.hpp"

#include <map>
#include <utility>

#if defined(KOVAR_HAVE_GTK4)
#include <gtk/gtk.h>
#endif

namespace kovar::ui_host {

#if defined(KOVAR_HAVE_GTK4)
ui::AgentDecision detail::confirm_native_approval(Gtk4NativeHost& host, std::string_view prompt,
                                                 ui::AgentHost::Time deadline, std::stop_token cancel) {
    const auto mapped = [&] {
        return host.native_ready() && gtk_widget_get_mapped(host.native_window());
    };
    if (!mapped()) return ui::AgentDecision::Deny;

    std::optional<ui::AgentDecision> decision;
    if (!host.present_confirmation(
            prompt.empty() ? "Allow the agent to open this section?" : std::string(prompt),
            [&](ui::AgentDecision result) { decision = result; })) {
        return ui::AgentDecision::Deny;
    }

    // The heartbeat wakes the GTK loop for cancellation and the deadline.
    auto* heartbeat = g_timeout_source_new(10);
    g_source_set_callback(heartbeat, +[](gpointer) -> gboolean { return G_SOURCE_CONTINUE; },
                          nullptr, nullptr);
    g_source_attach(heartbeat, nullptr);
    while (!decision && !cancel.stop_requested() && mapped() &&
           std::chrono::steady_clock::now() < deadline) {
        g_main_context_iteration(nullptr, TRUE);
    }
    g_source_destroy(heartbeat);
    g_source_unref(heartbeat);
    if (!decision) {
        // AgentBridge checks its deadline after an ordinary decision.
        const bool expired = !cancel.stop_requested() && mapped() &&
                             std::chrono::steady_clock::now() >= deadline;
        host.resolve_confirmation(expired ? ui::AgentDecision::Deny : ui::AgentDecision::Cancel);
    }
    return decision.value_or(ui::AgentDecision::Cancel);
}
#endif

struct Gtk4AgentBridge::Impl {
    Gtk4NativeHost* host;
    Gtk4AgentOptions options;
    std::unique_ptr<ui::AgentBridge> bridge;
    // Parents always precede their children in generation order.
    std::map<uint64_t, std::pair<uint32_t, std::optional<ui::AgentHandle>>> live;

    Impl(Gtk4NativeHost* host, Gtk4AgentOptions options)
        : host(host), options(std::move(options)) {}

    ui::AgentHost callbacks() {
        return {
            .allow = [this](const ui::AgentInvocation& call, std::string_view prompt,
                            ui::AgentHost::Time deadline, std::stop_token cancel) {
                if (auto confirm = options.confirm) return confirm(prompt, call);
                return confirm_native(prompt, deadline, cancel);
            },
            .authorize_expect = [this](const ui::AgentInvocation& call) {
                const auto authorize = options.authorize_expect;
                return authorize && authorize(call);
            },
        };
    }

    ui::AgentDecision confirm_native(std::string_view prompt, ui::AgentHost::Time deadline,
                                    std::stop_token cancel) {
#if defined(KOVAR_HAVE_GTK4)
        if (options.present_non_activating_prompt && host) {
            return detail::confirm_native_approval(*host, prompt, deadline, cancel);
        }
#else
        (void)prompt;
        (void)deadline;
        (void)cancel;
#endif
        return ui::AgentDecision::Deny;
    }
};

Gtk4AgentBridge::Gtk4AgentBridge(std::string_view hir, std::string_view sidecar,
                                 Gtk4NativeHost* host, Gtk4AgentOptions options)
    : impl_(std::make_unique<Impl>(host, std::move(options))) {
    impl_->bridge = std::make_unique<ui::AgentBridge>(hir, sidecar, impl_->callbacks());
}

Gtk4AgentBridge::Gtk4AgentBridge(std::span<const uint8_t> kview,
                                 const view_backend::ViewHostRegistry& registry, bool sandbox_mode,
                                 std::string_view sidecar, Gtk4NativeHost* host, Gtk4AgentOptions options)
    : impl_(std::make_unique<Impl>(host, std::move(options))) {
    impl_->bridge = std::make_unique<ui::AgentBridge>(kview, registry, sandbox_mode, sidecar,
                                                     impl_->callbacks());
}

Gtk4AgentBridge::~Gtk4AgentBridge() = default;

ui::AgentHandle Gtk4AgentBridge::mount(ui::AgentMount mount) {
    const auto parent = mount.parent;
    const auto handle = impl_->bridge->mount(std::move(mount));
    impl_->live.emplace(handle.generation, std::pair{handle.idx, parent});
    return handle;
}

bool Gtk4AgentBridge::unmount(ui::AgentHandle handle) {
    if (!impl_->bridge->unmount(handle)) return false;
    auto& live = impl_->live;
    for (auto cursor = live.erase(live.find(handle.generation)); cursor != live.end();) {
        const auto& parent = cursor->second.second;
        if (parent && !is_live(*parent)) cursor = live.erase(cursor);
        else ++cursor;
    }
    return true;
}

bool Gtk4AgentBridge::is_live(ui::AgentHandle handle) const noexcept {
    const auto found = impl_->live.find(handle.generation);
    return found != impl_->live.end() && found->second.first == handle.idx;
}

void Gtk4AgentBridge::set_host(Gtk4NativeHost* host) noexcept { impl_->host = host; }

void Gtk4AgentBridge::set_options(Gtk4AgentOptions options) {
    impl_->options = std::move(options);
}

std::string Gtk4AgentBridge::accessibility_tree_json() const {
    return impl_->host ? impl_->host->accessibility_tree_json() : "null";
}

std::string Gtk4AgentBridge::snapshot() { return impl_->bridge->snapshot(); }
std::string Gtk4AgentBridge::query(std::string_view request, std::stop_token cancel) {
    return impl_->bridge->query(request, cancel);
}
std::string Gtk4AgentBridge::act(std::string_view request, std::stop_token cancel) {
    return impl_->bridge->act(request, cancel);
}

} // namespace kovar::ui_host
