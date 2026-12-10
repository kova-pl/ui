#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/macos_dev_host.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/ui_host/macos_host.hpp"

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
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

std::string read_frozen_source_line(const DevHostLaunchConfig& config,
                                    std::string_view rel_file,
                                    uint32_t line_no) {
    if (config.worktree_root.empty() || rel_file.empty() || line_no == 0) return {};
    const auto full = std::filesystem::path(config.worktree_root) / rel_file;
    std::ifstream in(full);
    if (!in) return {};
    std::string line;
    uint32_t cur = 0;
    while (std::getline(in, line)) {
        if (++cur == line_no) return line;
    }
    return {};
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

struct MacNodeMeta {
    NodeId parent = kNoNode;
    std::vector<NodeId> children;
    PrimitiveKind primitive = PrimitiveKind::View;
    Role role = Role::None;
    std::string name;
    uint32_t generation = 1;
    std::string template_id;
    std::string instance_id;
    bool enabled = true;
    bool focused = false;
    float scroll_y = 0.0f;
    DevSourceProvenance provenance;
};

struct MountedMacWindow {
    DevHostLaunchConfig launch_cfg;
    std::unique_ptr<SimWindow> sim;
    std::unique_ptr<MacOsNativeHost> host;
    NodeId root = kNoNode;
    NodeId prepended_banner = kNoNode;
    NodeId header_text = kNoNode;
    NodeId button = kNoNode;
    NodeId button_label = kNoNode;
    NodeId input = kNoNode;
    NodeId scroll = kNoNode;
    std::vector<NodeId> row_nodes;
    NodeId popup_overlay = kNoNode;
    NodeId popup_label = kNoNode;
    uint32_t next_node_gen = 1;
    uint64_t next_row_instance_seq = 0;
    std::unordered_map<NodeId, MacNodeMeta> meta;
    MinimalDevAppSnapshot snapshot;
};

std::string primitive_tag(PrimitiveKind p) {
    switch (p) {
    case PrimitiveKind::View: return "VIEW";
    case PrimitiveKind::Text: return "TEXT";
    case PrimitiveKind::Input: return "INPUT";
    case PrimitiveKind::Scroll: return "SCROLL";
    case PrimitiveKind::Overlay: return "OVERLAY";
    case PrimitiveKind::Canvas: return "CANVAS";
    default: return "VIEW";
    }
}

NodeId add_tracked_node(MountedMacWindow& win,
                        NodeId parent,
                        PrimitiveKind primitive,
                        Role role,
                        std::string name,
                        float width,
                        float height,
                        std::string text,
                        std::string template_id,
                        std::string instance_id,
                        bool has_provenance,
                        std::string rel_file,
                        uint32_t line,
                        uint32_t col) {
    NodeSpec spec;
    spec.primitive = primitive;
    spec.role = role;
    spec.name = name;
    spec.text = std::move(text);
    if (width >= 0.0f) spec.style.width = width;
    if (height >= 0.0f) spec.style.height = height;
    const NodeId id = win.sim->create_node(parent, std::move(spec));

    MacNodeMeta m;
    m.parent = parent;
    m.primitive = primitive;
    m.role = role;
    m.name = std::move(name);
    m.generation = win.next_node_gen++;
    m.template_id = std::move(template_id);
    m.instance_id = std::move(instance_id);
    if (has_provenance) {
        m.provenance.resolved = true;
        m.provenance.relative_file = std::move(rel_file);
        m.provenance.line = line;
        m.provenance.column = col;
        m.provenance.build_source_revision = win.launch_cfg.source_revision;
        m.provenance.build_identity = win.launch_cfg.build_identity;
        m.provenance.frozen_snippet =
            read_frozen_source_line(win.launch_cfg, m.provenance.relative_file, line);
    }
    win.meta[id] = std::move(m);
    if (parent != kNoNode && win.meta.contains(parent)) {
        win.meta[parent].children.push_back(id);
    }
    return id;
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
            win->launch_cfg = config;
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

            win->root = add_tracked_node(*win, kNoNode, PrimitiveKind::View, Role::Group,
                                         "DevHostRoot", w, h, {}, "tpl_dev_root", "inst_root_0",
                                         true, "app/dev_view.kova", 10, 5);
            Style root_style;
            root_style.width = w;
            root_style.height = h;
            root_style.direction = Direction::Column;
            win->sim->set_style(win->root, root_style);

            win->header_text = add_tracked_node(*win, win->root, PrimitiveKind::Text, Role::Heading,
                                                "ResourceHeader", w - 32.0f, 28.0f, resource_label,
                                                "tpl_header_text", "inst_header_0",
                                                true, "app/dev_view.kova", 14, 9);
            win->button = add_tracked_node(*win, win->root, PrimitiveKind::View, Role::Button,
                                           "IncrementButton", 180.0f, 32.0f, {},
                                           "tpl_action_button", "inst_btn_increment",
                                           true, "app/dev_view.kova", 18, 9);
            win->button_label = add_tracked_node(*win, win->button, PrimitiveKind::Text, Role::Text,
                                                 "IncrementLabel", 180.0f, 32.0f, "Clicks: 0",
                                                 "tpl_button_label", "inst_btn_label_0",
                                                 true, "app/dev_view.kova", 19, 13);
            win->input = add_tracked_node(*win, win->root, PrimitiveKind::Input, Role::TextBox,
                                          "DevTextInput", 280.0f, 32.0f, win->snapshot.input_text,
                                          "tpl_text_input", "inst_input_primary",
                                          true, "app/dev_view.kova", 23, 9);
            win->scroll = add_tracked_node(*win, win->root, PrimitiveKind::Scroll, Role::List,
                                           "DevScrollList", 320.0f, 120.0f, {},
                                           "tpl_virtual_list", "inst_scroll_0",
                                           true, "app/dev_view.kova", 27, 9);
            for (size_t i = 0; i < win->snapshot.scroll_items.size(); ++i) {
                const uint64_t rseq = win->next_row_instance_seq++;
                const std::string row_inst = "inst_row_key_" + std::to_string(rseq);
                const NodeId row = add_tracked_node(
                    *win, win->scroll, PrimitiveKind::View, Role::ListItem,
                    "Row" + std::to_string(rseq), 300.0f, 28.0f, {},
                    "tpl_list_row", row_inst,
                    true, "app/dev_view.kova", 30, 13);
                add_tracked_node(
                    *win, row, PrimitiveKind::Text, Role::Text,
                    "RowText" + std::to_string(rseq), 300.0f, 28.0f,
                    win->snapshot.scroll_items[i],
                    "tpl_list_row_text", row_inst + "_text",
                    true, "app/dev_view.kova", 31, 17);
                win->row_nodes.push_back(row);
            }
            win->popup_overlay = add_tracked_node(*win, win->root, PrimitiveKind::Overlay,
                                                  Role::Dialog, "DevPopupOverlay", 240.0f, 80.0f, {},
                                                  "tpl_popup_overlay", "inst_popup_0",
                                                  true, "app/dev_view.kova", 36, 9);
            win->popup_label = add_tracked_node(*win, win->popup_overlay, PrimitiveKind::Text, Role::Text,
                                                "PopupLabel", 220.0f, 28.0f, "Popup Ready",
                                                "tpl_popup_label", "inst_popup_label_0",
                                                true, "app/dev_view.kova", 37, 13);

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
            if (action == "input.set_selection") {
                const auto sep = payload.find(':');
                if (sep != std::string_view::npos) {
                    try {
                        win.snapshot.selection_start = static_cast<uint32_t>(std::stoul(std::string(payload.substr(0, sep))));
                        win.snapshot.selection_end = static_cast<uint32_t>(std::stoul(std::string(payload.substr(sep + 1))));
                    } catch (...) {
                        win.snapshot.selection_start = 0;
                        win.snapshot.selection_end = 0;
                    }
                }
                out_detail = "selection=" + std::to_string(win.snapshot.selection_start) + ":" +
                             std::to_string(win.snapshot.selection_end);
                return true;
            }
            if (action == "header.set_text") {
                win.snapshot.header_override = std::string(payload);
                const std::string txt = win.snapshot.header_override.empty()
                                            ? load_resource_label(win.launch_cfg)
                                            : win.snapshot.header_override;
                win.snapshot.loaded_resource_label = txt;
                win.sim->set_text(win.header_text, txt);
                win.host->apply(win.sim->commit());
                out_detail = "header=" + txt;
                return true;
            }
            if (action == "button.set_label") {
                win.snapshot.button_label_override = std::string(payload);
                const std::string lbl = win.snapshot.button_label_override.empty()
                                            ? ("Clicks: " + std::to_string(win.snapshot.button_clicks))
                                            : win.snapshot.button_label_override;
                win.sim->set_text(win.button_label, lbl);
                win.host->apply(win.sim->commit());
                out_detail = "button_label=" + lbl;
                return true;
            }
            if (action == "button.set_width") {
                float bw = 180.0f;
                try { bw = std::max(40.0f, std::stof(std::string(payload))); } catch (...) { bw = 180.0f; }
                win.snapshot.button_width = bw;
                Style bs;
                bs.width = bw;
                bs.height = 32.0f;
                win.sim->set_style(win.button, bs);
                win.sim->set_style(win.button_label, bs);
                win.host->apply(win.sim->commit());
                out_detail = "button_width=" + std::to_string(bw);
                return true;
            }
            if (action == "scene.prepend_banner") {
                win.snapshot.prepended_banner_text = std::string(payload);
                if (payload.empty()) {
                    if (win.prepended_banner != kNoNode) {
                        auto& rch = win.meta[win.root].children;
                        rch.erase(std::remove(rch.begin(), rch.end(), win.prepended_banner), rch.end());
                        win.meta.erase(win.prepended_banner);
                        win.sim->remove_node(win.prepended_banner);
                        win.prepended_banner = kNoNode;
                        win.host->apply(win.sim->commit());
                    }
                } else {
                    if (win.prepended_banner == kNoNode) {
                        NodeSpec spec;
                        spec.primitive = PrimitiveKind::Text;
                        spec.role = Role::Heading;
                        spec.name = "PrependedBanner";
                        spec.text = std::string(payload);
                        spec.style.width = 480.0f;
                        spec.style.height = 28.0f;
                        win.prepended_banner = win.sim->create_node(win.root, std::move(spec), win.header_text);
                        MacNodeMeta m;
                        m.parent = win.root;
                        m.primitive = PrimitiveKind::Text;
                        m.role = Role::Heading;
                        m.name = "PrependedBanner";
                        m.generation = win.next_node_gen++;
                        m.template_id = "tpl_prepended_banner";
                        m.instance_id = "inst_banner_0";
                        m.provenance.resolved = true;
                        m.provenance.relative_file = "app/dev_view.kova";
                        m.provenance.line = 12;
                        m.provenance.column = 9;
                        m.provenance.build_source_revision = win.launch_cfg.source_revision;
                        m.provenance.build_identity = win.launch_cfg.build_identity;
                        win.meta[win.prepended_banner] = std::move(m);
                        auto& rch = win.meta[win.root].children;
                        rch.insert(rch.begin(), win.prepended_banner);
                    } else {
                        win.sim->set_text(win.prepended_banner, std::string(payload));
                    }
                    win.host->apply(win.sim->commit());
                }
                out_detail = "banner=" + win.snapshot.prepended_banner_text;
                return true;
            }
            if (action == "scroll.set_y") {
                float y = 0.0f;
                try {
                    y = std::stof(std::string(payload));
                } catch (...) {
                    y = 0.0f;
                }
                const float cur_y = win.meta[win.scroll].scroll_y;
                const float dy = y - cur_y;
                win.snapshot.scroll_y = y;
                win.meta[win.scroll].scroll_y = y;
                if (dy != 0.0f) {
                    win.sim->scroll_node(win.scroll, 0.0f, dy);
                    win.host->apply(win.sim->last_batch());
                }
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
            if (action == "list.reorder_reverse") {
                std::reverse(win.row_nodes.begin(), win.row_nodes.end());
                std::reverse(win.snapshot.scroll_items.begin(), win.snapshot.scroll_items.end());
                win.meta[win.scroll].children = win.row_nodes;
                win.sim->reorder_children(win.scroll, win.row_nodes);
                win.host->apply(win.sim->commit());
                out_detail = "reordered=" + std::to_string(win.row_nodes.size());
                return true;
            }
            if (action == "list.delete_first_and_append") {
                if (!win.row_nodes.empty()) {
                    const NodeId victim = win.row_nodes.front();
                    if (win.meta.contains(victim)) {
                        for (NodeId ch : win.meta[victim].children) {
                            win.meta.erase(ch);
                        }
                    }
                    win.meta.erase(victim);
                    win.row_nodes.erase(win.row_nodes.begin());
                    win.meta[win.scroll].children = win.row_nodes;
                    if (!win.snapshot.scroll_items.empty()) {
                        win.snapshot.scroll_items.erase(win.snapshot.scroll_items.begin());
                    }
                    win.sim->remove_node(victim);
                    win.host->apply(win.sim->commit());
                }
                const bool missing_prov = payload.starts_with("untracked:");
                const std::string text_val =
                    missing_prov ? std::string(payload.substr(10)) : std::string(payload);
                const uint64_t rseq = win.next_row_instance_seq++;
                const std::string row_inst = "inst_row_key_" + std::to_string(rseq);
                const NodeId new_row = add_tracked_node(
                    win, win.scroll, PrimitiveKind::View, Role::ListItem,
                    "Row" + std::to_string(rseq), 300.0f, 28.0f, {},
                    "tpl_list_row", row_inst,
                    !missing_prov, missing_prov ? "" : "app/dev_view.kova",
                    missing_prov ? 0 : 30, missing_prov ? 0 : 13);
                add_tracked_node(
                    win, new_row, PrimitiveKind::Text, Role::Text,
                    "RowText" + std::to_string(rseq), 300.0f, 28.0f, text_val,
                    "tpl_list_row_text", row_inst + "_text",
                    !missing_prov, missing_prov ? "" : "app/dev_view.kova",
                    missing_prov ? 0 : 31, missing_prov ? 0 : 17);
                win.row_nodes.push_back(new_row);
                win.snapshot.scroll_items.push_back(text_val);
                win.host->apply(win.sim->commit());
                out_detail = "appended=" + row_inst;
                return true;
            }
            if (action == "control.set_enabled") {
                const bool en = (payload != "button:false");
                win.sim->set_subtree_inactive(win.button, !en);
                win.meta[win.button].enabled = en;
                win.host->apply(win.sim->commit());
                out_detail = en ? "enabled=true" : "enabled=false";
                return true;
            }
            if (action == "control.focus") {
                for (auto& [_, m] : win.meta) m.focused = false;
                if (payload == "input") {
                    win.meta[win.input].focused = true;
                    win.sim->focus_input(win.input);
                } else if (payload == "button") {
                    win.meta[win.button].focused = true;
                    win.sim->focus_input(win.button);
                }
                out_detail = "focused=" + std::string(payload);
                return true;
            }
                        if (action == "scene.apply_fixture") {
                std::istringstream iss{std::string(payload)};
                std::string fx_id, route, clicks_s, scroll_s, popup_s, input_s;
                std::getline(iss, fx_id);
                std::getline(iss, route);
                std::getline(iss, clicks_s);
                std::getline(iss, scroll_s);
                std::getline(iss, popup_s);
                std::getline(iss, input_s);
                try { win.snapshot.button_clicks = std::stoull(clicks_s); } catch (...) { win.snapshot.button_clicks = 0; }
                try { win.snapshot.scroll_y = std::stof(scroll_s); } catch (...) { win.snapshot.scroll_y = 0.0f; }
                win.snapshot.popup_open = (popup_s == "1");
                win.snapshot.input_text = input_s;
                win.snapshot.selection_start = 0;
                win.snapshot.selection_end = 0;
                win.snapshot.header_override.clear();
                win.snapshot.button_label_override.clear();
                win.snapshot.prepended_banner_text.clear();
                win.snapshot.button_width = 180.0f;
                if (win.prepended_banner != kNoNode) {
                    auto& rch = win.meta[win.root].children;
                    rch.erase(std::remove(rch.begin(), rch.end(), win.prepended_banner), rch.end());
                    win.meta.erase(win.prepended_banner);
                    win.sim->remove_node(win.prepended_banner);
                    win.prepended_banner = kNoNode;
                }
                Style default_bs;
                default_bs.width = 180.0f;
                default_bs.height = 32.0f;
                win.sim->set_style(win.button, default_bs);
                win.sim->set_style(win.button_label, default_bs);
                win.snapshot.loaded_resource_label = load_resource_label(win.launch_cfg);
                win.sim->set_text(win.header_text, win.snapshot.loaded_resource_label);

                for (auto& [_, m] : win.meta) {
                    m.generation = win.next_node_gen++;
                    m.enabled = true;
                    m.focused = false;
                }
                const float prev_mac_sy = win.meta[win.scroll].scroll_y;
                win.meta[win.scroll].scroll_y = win.snapshot.scroll_y;
                win.sim->set_subtree_inactive(win.button, false);
                win.sim->set_text(win.button_label, "Clicks: " + std::to_string(win.snapshot.button_clicks));
                win.sim->set_text(win.input, win.snapshot.input_text);
                win.host->apply(win.sim->commit());
                if (win.snapshot.scroll_y - prev_mac_sy != 0.0f) {
                    win.sim->scroll_node(win.scroll, 0.0f, win.snapshot.scroll_y - prev_mac_sy);
                    win.host->apply(win.sim->last_batch());
                }
                if (win.snapshot.popup_open) {
                    win.host->present_confirmation("Fixture Popup");
                } else {
                    win.host->dismiss_confirmation();
                }
                out_detail = "fixture=" + fx_id;
                return true;
            }
            if (action == "scene.sync_code_epoch") {
                std::istringstream iss{std::string(payload)};
                std::string srev, bid, rpath;
                std::getline(iss, srev);
                std::getline(iss, bid);
                std::getline(iss, rpath);
                if (!srev.empty()) win.launch_cfg.source_revision = srev;
                if (!bid.empty()) win.launch_cfg.build_identity = bid;
                if (!rpath.empty()) win.launch_cfg.resource_path = rpath;
                if (win.row_nodes.size() > 3 && win.snapshot.scroll_items.size() > 3) {
                    win.snapshot.scroll_items[2] = "Item 2 — " + win.launch_cfg.source_revision;
                    win.snapshot.scroll_items[3] = "Item 3 — " + win.launch_cfg.build_identity;
                    if (win.meta.contains(win.row_nodes[2]) && !win.meta[win.row_nodes[2]].children.empty()) {
                        win.sim->set_text(win.meta[win.row_nodes[2]].children.front(), win.snapshot.scroll_items[2]);
                    }
                    if (win.meta.contains(win.row_nodes[3]) && !win.meta[win.row_nodes[3]].children.empty()) {
                        win.sim->set_text(win.meta[win.row_nodes[3]].children.front(), win.snapshot.scroll_items[3]);
                    }
                    if (!rpath.empty() && win.snapshot.header_override.empty()) {
                        win.snapshot.loaded_resource_label = load_resource_label(win.launch_cfg);
                        win.sim->set_text(win.header_text, win.snapshot.loaded_resource_label);
                    }
                    win.host->apply(win.sim->commit());
                }
                out_detail = "synced_epoch";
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

    std::vector<DevSceneNodeSnapshot> inspect_scene_nodes(
        std::string_view target_id) const override {
        @autoreleasepool {
            auto it = windows_.find(std::string(target_id));
            if (it == windows_.end() || !it->second || !it->second->host) return {};
            const auto& win = *it->second;
            if (!win.meta.contains(win.root)) return {};

            std::vector<DevSceneNodeSnapshot> out;
            auto visit = [&](const auto& self, NodeId id, int64_t parent_backend_id) -> void {
                auto mit = win.meta.find(id);
                if (mit == win.meta.end()) return;
                const auto& m = mit->second;
                const int64_t bid = make_backend_node_id(id, m.generation);
                const auto rect = win.host->bounds_of(id);

                DevSceneNodeSnapshot snap;
                snap.slot_id = id;
                snap.node_generation = m.generation;
                snap.backend_node_id = bid;
                snap.parent_backend_node_id = parent_backend_id;
                snap.primitive = primitive_tag(m.primitive);
                const std::string_view aria = kova::ui::aria_role(m.role);
                snap.role = !aria.empty() ? std::string(aria)
                                          : (m.role == Role::Text ? "StaticText" : "generic");
                snap.name = m.name;
                snap.value = win.host->text_of(id);
                snap.template_id = m.template_id;
                snap.instance_id = m.instance_id;
                snap.native_peer_id =
                    "appkit_peer_" + std::to_string(id) + "_g" + std::to_string(m.generation);
                snap.enabled = m.enabled;
                snap.focused = m.focused;
                snap.clips_children = (m.primitive == PrimitiveKind::Scroll);
                snap.local_x = rect.x;
                snap.local_y = rect.y;
                snap.width = rect.w;
                snap.height = rect.h;
                snap.scroll_y = m.scroll_y;
                snap.provenance = m.provenance;

                for (NodeId ch : m.children) {
                    auto cmit = win.meta.find(ch);
                    if (cmit == win.meta.end()) continue;
                    snap.child_backend_node_ids.push_back(
                        make_backend_node_id(ch, cmit->second.generation));
                }
                out.push_back(std::move(snap));

                for (NodeId ch : m.children) {
                    self(self, ch, bid);
                }
            };
            visit(visit, win.root, 0);
            return out;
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
