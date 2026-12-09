#include "kova/dev/macos_dev_host.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/ui_host/macos_host.hpp"

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>

#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace kova::dev {

namespace {

using kova::ui::Direction;
using kova::ui::NodeId;
using kova::ui::NodeSpec;
using kova::ui::PrimitiveKind;
using kova::ui::Role;
using kova::ui::SimWindow;
using kova::ui::Style;
using kova::ui::Viewport;
using kova::ui::kNoNode;
using kova::ui_host::MacOsActivationPolicy;
using kova::ui_host::MacOsHostOptions;
using kova::ui_host::MacOsNativeHost;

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

GraphicsSessionProbe probe_macos_window_server() {
    GraphicsSessionProbe probe;
    probe.is_macos_platform = true;
    CFDictionaryRef dict = CGSessionCopyCurrentDictionary();
    if (dict != nullptr) {
        const void* on_console = CFDictionaryGetValue(dict, kCGSessionOnConsoleKey);
        const bool console_active =
            (on_console != nullptr && CFGetTypeID(on_console) == CFBooleanGetTypeID() &&
             CFBooleanGetValue(static_cast<CFBooleanRef>(on_console)));
        CFRelease(dict);
        probe.window_server_available = console_active;
        probe.detail = console_active ? "macos_window_server_console_session"
                                      : "macos_window_server_session_off_console";
        return probe;
    }
    probe.window_server_available = false;
    probe.detail = "macos_no_window_server_session";
    return probe;
}

struct MountedMacWindow {
    std::unique_ptr<SimWindow> sim;
    std::unique_ptr<MacOsNativeHost> host;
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

class MacOsDevHostAdapter final : public NativeDevHostAdapter {
public:
    MacOsDevHostAdapter() = default;
    ~MacOsDevHostAdapter() override { teardown_all(); }

    std::string_view backend_name() const noexcept override { return "macos_appkit"; }

    GraphicsSessionProbe probe_graphics_session() const override {
        return probe_macos_window_server();
    }

    DevHostCapabilityManifest build_capabilities(
        const GraphicsSessionProbe& probe) const override {
        return DevHostCapabilityManifest::conservative_macos(probe);
    }

    bool open_native_window(const WindowTarget& target,
                            const DevHostLaunchConfig& config) override {
        @autoreleasepool {
            auto win = std::make_unique<MountedMacWindow>();
            const float w = static_cast<float>(config.window_width > 0 ? config.window_width : 720);
            const float h = static_cast<float>(config.window_height > 0 ? config.window_height : 520);

            MacOsHostOptions opts;
            opts.title = target.window_title;
            opts.width = static_cast<uint32_t>(w);
            opts.height = static_cast<uint32_t>(h);
            opts.non_activating_panel = config.non_activating_panel;
            opts.activation_policy = MacOsActivationPolicy::Accessory;

            win->host = std::make_unique<MacOsNativeHost>(opts);
            win->sim = std::make_unique<SimWindow>(Viewport{w, h}, MacOsNativeHost::measure_text);

            const std::string resource_label = load_resource_label(config);
            win->snapshot.loaded_resource_label = resource_label;
            win->snapshot.input_text = "initial";
            win->snapshot.scroll_items = {
                "Item 0 — " + config.worktree_id,
                "Item 1 — " + config.app_name,
                "Item 2 — " + config.source_revision,
                "Item 3 — " + config.build_identity,
                "Item 4 — " + resource_label,
                "Item 5 — AppKit Scroll Row",
            };

            // Minimal real AppKit dev app: button, text input, scrollable list, and popup overlay.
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
            if (target.kind == WindowKind::NativePopup) {
                win->host->create_panel();
            }

            windows_[target.target_id] = std::move(win);
            return true;
        }
    }

    bool close_native_window(std::string_view target_id) override {
        @autoreleasepool {
            auto it = windows_.find(std::string(target_id));
            if (it == windows_.end()) return false;
            if (it->second && it->second->host) {
                it->second->host->dismiss_confirmation();
                it->second->host->destroy_panel();
            }
            windows_.erase(it);
            return true;
        }
    }

    bool dispatch_window_action(std::string_view target_id,
                                std::string_view action,
                                std::string_view payload,
                                std::string& out_detail) override {
        @autoreleasepool {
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
                out_detail = "text=" + win.host->text_of(win.input);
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
                    payload.empty() ? "Kova Dev Popup" : std::string(payload));
                out_detail = "popup=open";
                return true;
            }
            if (action == "popup.close") {
                win.snapshot.popup_open = false;
                win.host->dismiss_confirmation();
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
    }

    void teardown_all() override {
        @autoreleasepool {
            for (auto& [_, win] : windows_) {
                if (win && win->host) {
                    win->host->dismiss_confirmation();
                    win->host->destroy_panel();
                }
            }
            windows_.clear();
        }
    }

    size_t live_native_window_count() const noexcept override { return windows_.size(); }

    MinimalDevAppSnapshot app_snapshot(std::string_view target_id) const override {
        auto it = windows_.find(std::string(target_id));
        if (it == windows_.end() || !it->second) return {};
        return it->second->snapshot;
    }

private:
    std::unordered_map<std::string, std::unique_ptr<MountedMacWindow>> windows_;
};

} // namespace

std::unique_ptr<NativeDevHostAdapter> create_macos_appkit_dev_host_adapter() {
    return std::make_unique<MacOsDevHostAdapter>();
}

} // namespace kova::dev
