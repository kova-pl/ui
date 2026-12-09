#include "kova/dev/macos_dev_host.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/ui_host/gtk4_host.hpp"

#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace kova::dev {

namespace {

using kova::ui::AgentDecision;
using kova::ui::Direction;
using kova::ui::NodeId;
using kova::ui::NodeSpec;
using kova::ui::PrimitiveKind;
using kova::ui::Role;
using kova::ui::SimWindow;
using kova::ui::Style;
using kova::ui::Viewport;
using kova::ui::kNoNode;
using kova::ui_host::Gtk4NativeHost;

std::string load_resource_label(const DevHostLaunchConfig& config) {
    if (!config.resource_path.empty()) {
        std::ifstream in(config.resource_path);
        std::string line;
        if (in && std::getline(in, line) && !line.empty()) {
            return line;
        }
    }
    return config.app_name + "@" + config.worktree_id;
}

GraphicsSessionProbe probe_linux_display_server() {
    GraphicsSessionProbe probe;
    probe.is_macos_platform = false;
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    if (wayland != nullptr && wayland[0] != '\0') {
        probe.window_server_available = true;
        probe.detail = "linux_wayland_display_session";
        return probe;
    }
    const char* x11 = std::getenv("DISPLAY");
    if (x11 != nullptr && x11[0] != '\0') {
        probe.window_server_available = true;
        probe.detail = "linux_x11_display_session";
        return probe;
    }
    probe.window_server_available = false;
    probe.detail = "linux_no_display_server_session";
    return probe;
}

struct MountedGtk4Window {
    std::unique_ptr<SimWindow> sim;
    std::unique_ptr<Gtk4NativeHost> host;
    NodeId root = kNoNode;
    NodeId header_text = kNoNode;
    NodeId button = kNoNode;
    NodeId button_label = kNoNode;
    NodeId input = kNoNode;
    NodeId scroll = kNoNode;
    NodeId popup_overlay = kNoNode;
    MinimalDevAppSnapshot snapshot;
};

NodeId add_node(SimWindow& sim,
                NodeId parent,
                PrimitiveKind primitive,
                Role role,
                std::string name,
                float width,
                float height,
                std::string text = {}) {
    NodeSpec spec;
    spec.primitive = primitive;
    spec.role = role;
    spec.name = std::move(name);
    spec.text = std::move(text);
    if (width >= 0.0f) spec.style.width = width;
    if (height >= 0.0f) spec.style.height = height;
    return sim.create_node(parent, std::move(spec));
}

class Gtk4DevHostAdapter final : public NativeDevHostAdapter {
public:
    Gtk4DevHostAdapter() = default;
    ~Gtk4DevHostAdapter() override { teardown_all(); }

    std::string_view backend_name() const noexcept override { return "gtk4"; }

    GraphicsSessionProbe probe_graphics_session() const override {
        return probe_linux_display_server();
    }

    DevHostCapabilityManifest build_capabilities(
        const GraphicsSessionProbe& probe) const override {
        return DevHostCapabilityManifest::conservative_gtk4(probe);
    }

    bool open_native_window(const WindowTarget& target,
                            const DevHostLaunchConfig& config) override {
        auto win = std::make_unique<MountedGtk4Window>();
        const float w = static_cast<float>(config.window_width > 0 ? config.window_width : 720);
        const float h = static_cast<float>(config.window_height > 0 ? config.window_height : 520);

        win->host = std::make_unique<Gtk4NativeHost>(Viewport{w, h});
        win->sim = std::make_unique<SimWindow>(Viewport{w, h});

        const std::string resource_label = load_resource_label(config);
        win->snapshot.loaded_resource_label = resource_label;
        win->snapshot.input_text = "initial";
        win->snapshot.scroll_items = {
            "Item 0 — " + config.worktree_id,
            "Item 1 — " + config.app_name,
            "Item 2 — " + config.source_revision,
            "Item 3 — " + config.build_identity,
            "Item 4 — " + resource_label,
            "Item 5 — GTK4 Scroll Row",
        };

        // Minimal GTK4 dev app: button, text input, scrollable list, and popup overlay.
        win->root = add_node(*win->sim, kNoNode, PrimitiveKind::View, Role::Group,
                             "DevHostRoot", w, h);
        Style root_style;
        root_style.width = w;
        root_style.height = h;
        root_style.direction = Direction::Column;
        win->sim->set_style(win->root, root_style);

        win->header_text = add_node(*win->sim, win->root, PrimitiveKind::Text, Role::Heading,
                                    "ResourceHeader", w - 32.0f, 28.0f, resource_label);
        win->button = add_node(*win->sim, win->root, PrimitiveKind::View, Role::Button,
                               "IncrementButton", 180.0f, 32.0f);
        win->button_label = add_node(*win->sim, win->button, PrimitiveKind::Text, Role::Text,
                                     "IncrementLabel", 180.0f, 32.0f, "Clicks: 0");
        win->input = add_node(*win->sim, win->root, PrimitiveKind::Input, Role::TextBox,
                              "DevTextInput", 280.0f, 32.0f, win->snapshot.input_text);
        win->scroll = add_node(*win->sim, win->root, PrimitiveKind::Scroll, Role::List,
                               "DevScrollList", 320.0f, 120.0f);
        for (size_t i = 0; i < win->snapshot.scroll_items.size(); ++i) {
            NodeId row = add_node(*win->sim, win->scroll, PrimitiveKind::View, Role::ListItem,
                                  "Row" + std::to_string(i), 300.0f, 28.0f);
            add_node(*win->sim, row, PrimitiveKind::Text, Role::Text,
                     "RowText" + std::to_string(i), 300.0f, 28.0f,
                     win->snapshot.scroll_items[i]);
        }
        win->popup_overlay = add_node(*win->sim, win->root, PrimitiveKind::Overlay,
                                      Role::Dialog, "DevPopupOverlay", 240.0f, 80.0f);
        add_node(*win->sim, win->popup_overlay, PrimitiveKind::Text, Role::Text,
                 "PopupLabel", 220.0f, 28.0f, "Popup Ready");

        win->host->apply(win->sim->commit());
        windows_[target.target_id] = std::move(win);
        return true;
    }

    bool close_native_window(std::string_view target_id) override {
        auto it = windows_.find(std::string(target_id));
        if (it == windows_.end()) return false;
        if (it->second && it->second->host && it->second->host->confirmation_visible()) {
            it->second->host->resolve_confirmation(AgentDecision::Deny);
        }
        windows_.erase(it);
        return true;
    }

    bool dispatch_window_action(std::string_view target_id,
                                std::string_view action,
                                std::string_view payload,
                                std::string& out_detail) override {
        auto it = windows_.find(std::string(target_id));
        if (it == windows_.end() || !it->second) {
            out_detail = "window_not_found";
            return false;
        }
        auto& win = *it->second;
        if (action == "button.click") {
            win.snapshot.button_clicks += 1;
            const std::string label = "Clicks: " + std::to_string(win.snapshot.button_clicks);
            win.sim->set_text(win.button_label, label);
            win.host->apply(win.sim->commit());
            out_detail = "clicks=" + std::to_string(win.snapshot.button_clicks);
            return true;
        }
        if (action == "input.set_text") {
            win.snapshot.input_text = std::string(payload);
            win.sim->set_text(win.input, win.snapshot.input_text);
            win.host->apply(win.sim->commit());
            out_detail = "text=" + win.host->node(win.input).text;
            return true;
        }
        if (action == "scroll.set_y") {
            float y = 0.0f;
            try {
                y = std::stof(std::string(payload));
            } catch (...) {
                y = 0.0f;
            }
            win.snapshot.scroll_y = y;
            win.sim->scroll_node(win.scroll, 0.0f, y);
            win.host->apply(win.sim->last_batch());
            out_detail = "scroll_y=" + std::to_string(y);
            return true;
        }
        if (action == "popup.open") {
            win.snapshot.popup_open = true;
            win.host->present_confirmation(
                payload.empty() ? "Kova Dev Popup" : std::string(payload),
                [](AgentDecision) {});
            out_detail = "popup=open";
            return true;
        }
        if (action == "popup.close") {
            win.snapshot.popup_open = false;
            if (win.host->confirmation_visible()) {
                win.host->resolve_confirmation(AgentDecision::Deny);
            }
            out_detail = "popup=closed";
            return true;
        }
        if (action == "accessibility.tree") {
            out_detail = win.host->accessibility_tree_json();
            return true;
        }
        out_detail = "unknown_action";
        return false;
    }

    void teardown_all() override {
        for (auto& [_, win] : windows_) {
            if (win && win->host && win->host->confirmation_visible()) {
                win->host->resolve_confirmation(AgentDecision::Deny);
            }
        }
        windows_.clear();
    }

    size_t live_native_window_count() const noexcept override { return windows_.size(); }

    MinimalDevAppSnapshot app_snapshot(std::string_view target_id) const override {
        auto it = windows_.find(std::string(target_id));
        if (it == windows_.end() || !it->second) return {};
        return it->second->snapshot;
    }

private:
    std::unordered_map<std::string, std::unique_ptr<MountedGtk4Window>> windows_;
};

} // namespace

std::unique_ptr<NativeDevHostAdapter> create_gtk4_dev_host_adapter() {
    return std::make_unique<Gtk4DevHostAdapter>();
}

} // namespace kova::dev
