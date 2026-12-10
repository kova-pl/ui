#include "kova/dev/macos_dev_host.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace kova::dev {

namespace {

constexpr int kCdpErrMethodNotSupported = -32601;
constexpr int kCdpErrCapabilityUnsupported = -32001;
constexpr int kCdpErrStaleTargetOrSession = -32002;

void append_json_escaped(std::string& out, std::string_view text) {
    out.push_back('"');
    for (unsigned char ch : text) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (ch < 0x20) {
                char buf[7];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                out += buf;
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    out.push_back('"');
}

std::string compute_run_tag_hex(std::string_view worktree_id, std::string_view run_id) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : worktree_id) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    h ^= static_cast<unsigned char>(':');
    h *= 1099511628211ULL;
    for (unsigned char c : run_id) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%08x", static_cast<uint32_t>((h >> 32) ^ (h & 0xFFFFFFFFULL)));
    return std::string(buf);
}

std::string read_resource_label(const DevHostLaunchConfig& config) {
    if (config.resource_path.empty()) {
        return config.app_name + "@" + config.worktree_id;
    }
    std::ifstream in(config.resource_path);
    if (!in) {
        return config.app_name + "@" + config.worktree_id;
    }
    std::string line;
    std::getline(in, line);
    if (line.empty()) {
        return config.app_name + "@" + config.worktree_id;
    }
    return line;
}

} // namespace

std::string_view to_string(DevHostLifecycleState state) noexcept {
    switch (state) {
    case DevHostLifecycleState::Created: return "created";
    case DevHostLifecycleState::Starting: return "starting";
    case DevHostLifecycleState::Ready: return "ready";
    case DevHostLifecycleState::Failed: return "failed";
    case DevHostLifecycleState::Stopping: return "stopping";
    case DevHostLifecycleState::Exited: return "exited";
    }
    return "unknown";
}

std::string_view to_string(CapabilityStatus status) noexcept {
    switch (status) {
    case CapabilityStatus::Supported: return "supported";
    case CapabilityStatus::Partial: return "partial";
    case CapabilityStatus::Unsupported: return "unsupported";
    case CapabilityStatus::Unimplemented: return "unimplemented";
    }
    return "unsupported";
}

std::string_view to_string(WindowKind kind) noexcept {
    switch (kind) {
    case WindowKind::NativeWindow: return "native_window";
    case WindowKind::NativePopup: return "native_popup";
    case WindowKind::CanvasSurface: return "canvas_surface";
    }
    return "native_window";
}

std::string_view to_string(GraphicsSessionDependency dep) noexcept {
    switch (dep) {
    case GraphicsSessionDependency::WindowServerRequired: return "window_server_required";
    case GraphicsSessionDependency::DisplayServerRequired: return "display_server_required";
    case GraphicsSessionDependency::HeadlessVirtualFb: return "headless_virtual_fb";
    case GraphicsSessionDependency::None: return "none";
    }
    return "window_server_required";
}

DevHostCapabilityManifest DevHostCapabilityManifest::conservative_macos(
    const GraphicsSessionProbe& probe) {
    DevHostCapabilityManifest m;
    m.backend = "macos_appkit";
    m.capture_scope = "multi_window";
    m.graphics_session_dependency = GraphicsSessionDependency::WindowServerRequired;
    m.input_delivery_mode = probe.window_server_available ? "hybrid_explicit"
                                                          : "semantic_invoke_only";
    m.full_browser_compatible = false;
    m.unknown_capability_policy = "unsupported";
    m.graphics_probe = probe;

    // Conservative boundary: KOV-605 (UIR-02) has not verified background capture/input yet.
    // Never claim background_non_intrusive=true or hidden-window support without WindowServer.
    m.capabilities = {
        {
            .name = "native_window_mount",
            .status = probe.window_server_available ? CapabilityStatus::Supported
                                                    : CapabilityStatus::Partial,
            .background_non_intrusive = false,
            .fallback = "requires_active_window_server_for_presentation",
            .reason = probe.window_server_available
                          ? "appkit_views_and_panels_available"
                          : "no_window_server_session_view_tree_only",
        },
        {
            .name = "native_accessibility_tree",
            .status = CapabilityStatus::Supported,
            .background_non_intrusive = false,
            .fallback = "none",
            .reason = "appkit_accessibility_tree_projection",
        },
        {
            .name = "foreground_window_capture",
            .status = probe.window_server_available ? CapabilityStatus::Partial
                                                    : CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "isolated_window_server_session",
            .reason = probe.window_server_available
                          ? "window_server_present_foreground_only"
                          : "no_window_server_session",
        },
        {
            .name = "background_non_intrusive_capture",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "foreground_or_isolated_window_server_session",
            .reason = "pending_kov_605_uir02_verification",
        },
        {
            .name = "background_non_intrusive_input",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "foreground_or_semantic_invoke_explicit",
            .reason = "pending_kov_605_uir02_verification",
        },
        {
            .name = "no_window_server_hidden_window",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "window_server_session_required",
            .reason = "window_server_required_no_hidden_window_spoof",
        },
        {
            .name = "semantic_invoke_explicit",
            .status = CapabilityStatus::Supported,
            .background_non_intrusive = false,
            .fallback = "none",
            .reason = "explicit_semantic_action_not_counted_as_hit_test",
        },
    };
    return m;
}

DevHostCapabilityManifest DevHostCapabilityManifest::conservative_gtk4(
    const GraphicsSessionProbe& probe) {
    DevHostCapabilityManifest m;
    m.backend = "gtk4";
    m.capture_scope = "multi_window";
    m.graphics_session_dependency = GraphicsSessionDependency::DisplayServerRequired;
    m.input_delivery_mode = probe.window_server_available ? "hybrid_explicit"
                                                          : "semantic_invoke_only";
    m.full_browser_compatible = false;
    m.unknown_capability_policy = "unsupported";
    m.graphics_probe = probe;

    m.capabilities = {
        {
            .name = "native_window_mount",
            .status = probe.window_server_available ? CapabilityStatus::Supported
                                                    : CapabilityStatus::Partial,
            .background_non_intrusive = false,
            .fallback = "requires_wayland_or_x11_display_server",
            .reason = probe.window_server_available
                          ? "gtk4_display_server_available"
                          : "no_display_server_retained_tree_only",
        },
        {
            .name = "native_accessibility_tree",
            .status = CapabilityStatus::Supported,
            .background_non_intrusive = false,
            .fallback = "none",
            .reason = "gtk4_accessibility_tree_projection",
        },
        {
            .name = "foreground_window_capture",
            .status = probe.window_server_available ? CapabilityStatus::Partial
                                                    : CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "isolated_display_server_session",
            .reason = probe.window_server_available
                          ? "display_server_present_foreground_only"
                          : "no_display_server_session",
        },
        {
            .name = "background_non_intrusive_capture",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "isolated_display_server_or_virtual_fb",
            .reason = "unverified_background_capture_on_gtk4",
        },
        {
            .name = "background_non_intrusive_input",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "foreground_or_semantic_invoke_explicit",
            .reason = "unverified_background_input_on_gtk4",
        },
        {
            .name = "no_window_server_hidden_window",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "display_server_session_required",
            .reason = "display_server_required_no_hidden_window_spoof",
        },
        {
            .name = "semantic_invoke_explicit",
            .status = CapabilityStatus::Supported,
            .background_non_intrusive = false,
            .fallback = "none",
            .reason = "explicit_semantic_action_not_counted_as_hit_test",
        },
    };
    return m;
}

DevHostCapabilityManifest DevHostCapabilityManifest::headless_harness(
    const GraphicsSessionProbe& probe) {
    DevHostCapabilityManifest m;
    m.backend = "headless_cdp_harness";
    m.capture_scope = "window";
    m.graphics_session_dependency = GraphicsSessionDependency::None;
    m.input_delivery_mode = "semantic_invoke_only";
    m.full_browser_compatible = false;
    m.unknown_capability_policy = "unsupported";
    m.graphics_probe = probe;

    m.capabilities = {
        {
            .name = "native_window_mount",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "macos_appkit_host",
            .reason = "headless_harness_has_no_appkit_window_server",
        },
        {
            .name = "background_non_intrusive_capture",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "macos_appkit_with_kov_605_verification",
            .reason = "headless_harness_cannot_claim_native_capture",
        },
        {
            .name = "background_non_intrusive_input",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "semantic_invoke_explicit",
            .reason = "headless_harness_cannot_claim_native_background_input",
        },
        {
            .name = "no_window_server_hidden_window",
            .status = CapabilityStatus::Unsupported,
            .background_non_intrusive = false,
            .fallback = "window_server_session_required",
            .reason = "window_server_required_no_hidden_window_spoof",
        },
        {
            .name = "semantic_invoke_explicit",
            .status = CapabilityStatus::Supported,
            .background_non_intrusive = false,
            .fallback = "none",
            .reason = "explicit_semantic_action_only",
        },
    };
    return m;
}

CapabilityStatus DevHostCapabilityManifest::query_capability(
    std::string_view name) const noexcept {
    for (const auto& entry : capabilities) {
        if (entry.name == name) {
            return entry.status;
        }
    }
    return CapabilityStatus::Unsupported;
}

bool DevHostCapabilityManifest::is_background_non_intrusive(
    std::string_view name) const noexcept {
    for (const auto& entry : capabilities) {
        if (entry.name == name) {
            return entry.status == CapabilityStatus::Supported && entry.background_non_intrusive;
        }
    }
    return false;
}

std::optional<DevHostCapabilityEntry> DevHostCapabilityManifest::find_capability(
    std::string_view name) const {
    for (const auto& entry : capabilities) {
        if (entry.name == name) {
            return entry;
        }
    }
    return std::nullopt;
}

std::string DevHostCapabilityManifest::to_json() const {
    std::string out;
    out.reserve(1024);
    out += "{";
    out += "\"schema\":";
    append_json_escaped(out, schema);
    out += ",\"product\":";
    append_json_escaped(out, product);
    out += ",\"protocol_version\":";
    append_json_escaped(out, protocol_version);
    out += ",\"backend\":";
    append_json_escaped(out, backend);
    out += ",\"capture_scope\":";
    append_json_escaped(out, capture_scope);
    out += ",\"graphics_session_dependency\":";
    append_json_escaped(out, to_string(graphics_session_dependency));
    out += ",\"input_delivery_mode\":";
    append_json_escaped(out, input_delivery_mode);
    out += ",\"full_browser_compatible\":";
    out += full_browser_compatible ? "true" : "false";
    out += ",\"unknown_capability_policy\":";
    append_json_escaped(out, unknown_capability_policy);
    out += ",\"graphics_probe\":{\"is_macos_platform\":";
    out += graphics_probe.is_macos_platform ? "true" : "false";
    out += ",\"window_server_available\":";
    out += graphics_probe.window_server_available ? "true" : "false";
    out += ",\"detail\":";
    append_json_escaped(out, graphics_probe.detail);
    out += "},\"capabilities\":{";
    for (size_t i = 0; i < capabilities.size(); ++i) {
        if (i > 0) out += ",";
        const auto& c = capabilities[i];
        append_json_escaped(out, c.name);
        out += ":{\"status\":";
        append_json_escaped(out, to_string(c.status));
        out += ",\"background_non_intrusive\":";
        out += c.background_non_intrusive ? "true" : "false";
        out += ",\"fallback\":";
        append_json_escaped(out, c.fallback);
        out += ",\"reason\":";
        append_json_escaped(out, c.reason);
        out += "}";
    }
    out += "}}";
    return out;
}

std::string DevHostCapabilityManifest::to_cdp_capabilities_json() const {
    const std::string_view page_status =
        (backend != "headless_cdp_harness") ? "partial" : "unsupported";
    const std::string_view ax_status =
        (query_capability("native_accessibility_tree") == CapabilityStatus::Supported)
            ? "supported"
            : "partial";
    std::string out;
    out.reserve(2048);
    out += "{";
    out += "\"schema\":\"kova.ui.cdp_capabilities.v1\",";
    out += "\"product\":";
    append_json_escaped(out, product);
    out += ",\"full_browser_compatible\":false,";
    out += "\"unknown_capability_policy\":\"unsupported\",";
    out += "\"error_codes\":[";
    out += "{\"code\":\"METHOD_NOT_SUPPORTED\",\"cdp_code\":-32601,\"meaning\":\"CDP method not implemented by this native host\"},";
    out += "{\"code\":\"CAPABILITY_UNSUPPORTED\",\"cdp_code\":-32001,\"meaning\":\"Requested platform or protocol capability is unsupported\"},";
    out += "{\"code\":\"STALE_TARGET_OR_SESSION\",\"cdp_code\":-32002,\"meaning\":\"Target or CDP session invalidated by window close or process restart\"},";
    out += "{\"code\":\"COORDINATE_OUT_OF_CLIP\",\"cdp_code\":-32003,\"meaning\":\"Point falls outside current viewport clip region\"},";
    out += "{\"code\":\"CAPTURE_BACKEND_FAILED\",\"cdp_code\":-32004,\"meaning\":\"Native capture backend failed; no CPU fallback spoof allowed\"},";
    out += "{\"code\":\"AMBIGUOUS_INSTANCE\",\"cdp_code\":-32005,\"meaning\":\"Multiple active runs match discovery query; explicit run_id required\"},";
    out += "{\"code\":\"ACTION_OCCLUDED_OR_DISABLED\",\"cdp_code\":-32006,\"meaning\":\"Hit-test target is occluded or disabled\"},";
    out += "{\"code\":\"FRAME_BARRIER_TIMEOUT\",\"cdp_code\":-32007,\"meaning\":\"Target build/epoch frame barrier did not complete before deadline\"}";
    out += "],\"domains\":{";
    out += "\"Discovery\":{\"status\":\"supported\",\"methods\":{\"GET /json/version\":\"supported\",\"GET /json/list\":\"supported\",\"GET /json/protocol\":\"supported\"},\"limitations\":[\"Reports KovaUI product identity; never spoofs Chrome\"]},";
    out += "\"Target\":{\"status\":\"supported\",\"methods\":{\"Target.setDiscoverTargets\":\"supported\",\"Target.getTargets\":\"supported\",\"Target.attachToTarget\":\"supported\",\"Target.detachFromTarget\":\"supported\"},\"limitations\":[\"Targets correspond to native windows, popups, or canvas surfaces\"]},";
    out += "\"Page\":{\"status\":";
    append_json_escaped(out, page_status);
    out += ",\"methods\":{\"Page.captureScreenshot\":";
    append_json_escaped(out, page_status);
    out += ",\"Page.getLayoutMetrics\":\"partial\",\"Page.reload\":\"supported\",\"Page.navigate\":\"unsupported\"},\"limitations\":[\"Background non-intrusive capture is unsupported pending KOV-605 verification\"]},";
    out += "\"Input\":{\"status\":\"partial\",\"methods\":{\"Input.dispatchMouseEvent\":\"partial\",\"Input.dispatchKeyEvent\":\"partial\",\"Input.insertText\":\"partial\",\"Input.imeSetComposition\":\"unsupported\"},\"limitations\":[\"Background non-intrusive input is unsupported pending KOV-605; semantic invoke is explicitly distinguished\"]},";
    out += "\"DOM\":{\"status\":\"partial\",\"methods\":{\"DOM.getDocument\":\"supported\",\"DOM.getBoxModel\":\"supported\",\"DOM.setAttributeValue\":\"unsupported\"},\"limitations\":[\"Read-only semantic projection; native styles are not fabricated as full CSS\"]},";
    out += "\"Accessibility\":{\"status\":";
    append_json_escaped(out, ax_status);
    out += ",\"methods\":{\"Accessibility.getFullAXTree\":";
    append_json_escaped(out, ax_status);
    out += "},\"limitations\":[\"Projected from native retained host accessibility tree\"]},";
    out += "\"Runtime\":{\"status\":\"unsupported\",\"methods\":{\"Runtime.evaluate\":\"unsupported\"},\"limitations\":[\"Runtime.evaluate never executes arbitrary JS or Kova source code\"]}";
    out += "}}";
    return out;
}

// --- HeadlessDevHostAdapter ---

HeadlessDevHostAdapter::HeadlessDevHostAdapter(bool simulate_window_server)
    : simulate_window_server_(simulate_window_server) {}

HeadlessDevHostAdapter::~HeadlessDevHostAdapter() {
    teardown_all();
}

std::string_view HeadlessDevHostAdapter::backend_name() const noexcept {
    return "headless_cdp_harness";
}

GraphicsSessionProbe HeadlessDevHostAdapter::probe_graphics_session() const {
    return GraphicsSessionProbe{
        .is_macos_platform = false,
        .window_server_available = simulate_window_server_,
        .detail = simulate_window_server_ ? "simulated_graphics_session" : "headless_no_window_server",
    };
}

DevHostCapabilityManifest HeadlessDevHostAdapter::build_capabilities(
    const GraphicsSessionProbe& probe) const {
    return DevHostCapabilityManifest::headless_harness(probe);
}

bool HeadlessDevHostAdapter::open_native_window(const WindowTarget& target,
                                                const DevHostLaunchConfig& config) {
    MinimalDevAppSnapshot snap;
    snap.input_text = "initial";
    snap.scroll_items = {
        "Row 0 — " + config.worktree_id,
        "Row 1 — " + config.app_name,
        "Row 2 — " + config.source_revision,
        "Row 3 — " + config.build_identity,
    };
    snap.loaded_resource_label = read_resource_label(config);
    windows_[target.target_id] = std::move(snap);
    return true;
}

bool HeadlessDevHostAdapter::close_native_window(std::string_view target_id) {
    return windows_.erase(std::string(target_id)) > 0;
}

bool HeadlessDevHostAdapter::dispatch_window_action(std::string_view target_id,
                                                    std::string_view action,
                                                    std::string_view payload,
                                                    std::string& out_detail) {
    auto it = windows_.find(std::string(target_id));
    if (it == windows_.end()) {
        out_detail = "window_not_found";
        return false;
    }
    auto& app = it->second;
    if (action == "button.click") {
        app.button_clicks += 1;
        out_detail = "clicks=" + std::to_string(app.button_clicks);
        return true;
    }
    if (action == "input.set_text") {
        app.input_text = std::string(payload);
        out_detail = "text=" + app.input_text;
        return true;
    }
    if (action == "input.set_selection") {
        const auto sep = payload.find(':');
        if (sep != std::string_view::npos) {
            try {
                app.selection_start = static_cast<uint32_t>(std::stoul(std::string(payload.substr(0, sep))));
                app.selection_end = static_cast<uint32_t>(std::stoul(std::string(payload.substr(sep + 1))));
            } catch (...) {
                app.selection_start = 0;
                app.selection_end = 0;
            }
        }
        out_detail = "selection=" + std::to_string(app.selection_start) + ":" + std::to_string(app.selection_end);
        return true;
    }
    if (action == "header.set_text") {
        app.header_override = std::string(payload);
        if (!app.header_override.empty()) {
            app.loaded_resource_label = app.header_override;
        }
        out_detail = "header=" + app.loaded_resource_label;
        return true;
    }
    if (action == "button.set_label") {
        app.button_label_override = std::string(payload);
        out_detail = "button_label=" + app.button_label_override;
        return true;
    }
    if (action == "button.set_width") {
        try {
            app.button_width = std::max(40.0f, std::stof(std::string(payload)));
        } catch (...) {
            app.button_width = 180.0f;
        }
        out_detail = "button_width=" + std::to_string(app.button_width);
        return true;
    }
    if (action == "scene.prepend_banner") {
        app.prepended_banner_text = std::string(payload);
        out_detail = "banner=" + app.prepended_banner_text;
        return true;
    }
    if (action == "scene.sync_code_epoch") {
        std::istringstream iss{std::string(payload)};
        std::string srev, bid, rpath;
        std::getline(iss, srev);
        std::getline(iss, bid);
        std::getline(iss, rpath);
        if (app.scroll_items.size() > 2 && !srev.empty()) app.scroll_items[2] = "Row 2 — " + srev;
        if (app.scroll_items.size() > 3 && !bid.empty()) app.scroll_items[3] = "Row 3 — " + bid;
        out_detail = "synced_epoch";
        return true;
    }
    if (action == "scroll.set_y") {
        try {
            app.scroll_y = std::stof(std::string(payload));
        } catch (...) {
            app.scroll_y = 0.0f;
        }
        out_detail = "scroll_y=" + std::to_string(app.scroll_y);
        return true;
    }
    if (action == "popup.open") {
        app.popup_open = true;
        out_detail = "popup=open";
        return true;
    }
    if (action == "popup.close") {
        app.popup_open = false;
        out_detail = "popup=closed";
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
        try { app.button_clicks = std::stoull(clicks_s); } catch (...) { app.button_clicks = 0; }
        try { app.scroll_y = std::stof(scroll_s); } catch (...) { app.scroll_y = 0.0f; }
        app.popup_open = (popup_s == "1");
        app.input_text = input_s;
        app.selection_start = 0;
        app.selection_end = 0;
        app.header_override.clear();
        app.button_label_override.clear();
        app.prepended_banner_text.clear();
        app.button_width = 180.0f;
        out_detail = "fixture=" + fx_id;
        return true;
    }
    out_detail = "unknown_action";
    return false;
}

void HeadlessDevHostAdapter::teardown_all() {
    windows_.clear();
}

size_t HeadlessDevHostAdapter::live_native_window_count() const noexcept {
    return windows_.size();
}

MinimalDevAppSnapshot HeadlessDevHostAdapter::app_snapshot(std::string_view target_id) const {
    auto it = windows_.find(std::string(target_id));
    if (it == windows_.end()) return {};
    return it->second;
}

// --- DevHostProcess ---

DevHostProcess::DevHostProcess(DevHostLaunchConfig config,
                               uint64_t process_generation,
                               std::unique_ptr<NativeDevHostAdapter> adapter)
    : config_(std::move(config)),
      process_generation_(process_generation),
      adapter_(std::move(adapter)) {
    if (!adapter_) {
        adapter_ = std::make_unique<HeadlessDevHostAdapter>(false);
    }
    const auto probe = adapter_->probe_graphics_session();
    capabilities_ = adapter_->build_capabilities(probe);
}

DevHostProcess::~DevHostProcess() {
    shutdown();
}

bool DevHostProcess::start(std::string* error_out) {
    if (state_ != DevHostLifecycleState::Created) {
        if (error_out) *error_out = "process_already_started";
        return false;
    }
    if (config_.worktree_id.empty() || config_.worktree_root.empty() ||
        config_.application_run_id.empty()) {
        mark_failed("missing_required_worktree_or_run_identity");
        if (error_out) *error_out = failure_reason_;
        return false;
    }
    state_ = DevHostLifecycleState::Starting;
    auto main_win = open_window(config_.app_name + " — Main", WindowKind::NativeWindow);
    if (!main_win.has_value()) {
        mark_failed("failed_to_open_main_window");
        if (error_out) *error_out = failure_reason_;
        return false;
    }
    auto session = attach_cdp_session(main_win->target_id, "controller");
    if (!session.has_value() || session->cdp_session_id == config_.application_run_id) {
        mark_failed("failed_to_attach_initial_cdp_session");
        if (error_out) *error_out = failure_reason_;
        return false;
    }
    frame_id_ = 1;
    return true;
}

bool DevHostProcess::mark_ready() {
    if (state_ != DevHostLifecycleState::Starting) {
        return false;
    }
    state_ = DevHostLifecycleState::Ready;
    return true;
}

void DevHostProcess::mark_failed(std::string reason) {
    failure_reason_ = std::move(reason);
    state_ = DevHostLifecycleState::Failed;
    teardown_resources_locked();
}

void DevHostProcess::shutdown() {
    if (state_ == DevHostLifecycleState::Exited) {
        return;
    }
    state_ = DevHostLifecycleState::Stopping;
    teardown_resources_locked();
    state_ = DevHostLifecycleState::Exited;
}

void DevHostProcess::teardown_resources_locked() {
    callbacks_.clear();
    for (auto& s : sessions_) {
        s.attached = false;
    }
    sessions_.clear();
    for (auto& w : windows_) {
        w.open = false;
    }
    windows_.clear();
    if (adapter_) {
        adapter_->teardown_all();
    }
}

std::optional<WindowTarget> DevHostProcess::open_window(std::string title, WindowKind kind) {
    if (state_ != DevHostLifecycleState::Starting && state_ != DevHostLifecycleState::Ready) {
        return std::nullopt;
    }
    WindowTarget target;
    const std::string rtag = compute_run_tag_hex(config_.worktree_id, config_.application_run_id);
    target.target_id = "tgt_" + rtag + "_g" + std::to_string(process_generation_) + "_" +
                       std::to_string(next_window_seq_++);
    target.window_title = title.empty() ? (config_.app_name + " — Window") : std::move(title);
    target.kind = kind;
    target.process_generation = process_generation_;
    target.open = true;

    if (!adapter_->open_native_window(target, config_)) {
        return std::nullopt;
    }
    windows_.push_back(target);
    return target;
}

bool DevHostProcess::close_window(std::string_view target_id) {
    auto it = std::find_if(windows_.begin(), windows_.end(), [&](const WindowTarget& w) {
        return w.target_id == target_id && w.open;
    });
    if (it == windows_.end()) {
        return false;
    }
    it->open = false;
    adapter_->close_native_window(target_id);
    windows_.erase(it);

    // Detach all CDP sessions and purge all callbacks bound to the closed window.
    sessions_.erase(std::remove_if(sessions_.begin(), sessions_.end(),
                                   [&](const CdpSessionHandle& s) {
                                       return s.target_id == target_id;
                                   }),
                    sessions_.end());
    callbacks_.erase(std::remove_if(callbacks_.begin(), callbacks_.end(),
                                    [&](const CallbackEntry& c) {
                                        return c.target_id == target_id;
                                    }),
                     callbacks_.end());
    return true;
}

std::vector<WindowTarget> DevHostProcess::live_windows() const {
    return windows_;
}

size_t DevHostProcess::live_window_count() const noexcept {
    return windows_.size();
}

size_t DevHostProcess::live_native_window_count() const noexcept {
    return adapter_ ? adapter_->live_native_window_count() : 0;
}

std::optional<CdpSessionHandle> DevHostProcess::attach_cdp_session(std::string_view target_id,
                                                                   std::string role) {
    if (state_ != DevHostLifecycleState::Starting && state_ != DevHostLifecycleState::Ready) {
        return std::nullopt;
    }
    const bool exists = std::any_of(windows_.begin(), windows_.end(), [&](const WindowTarget& w) {
        return w.target_id == target_id && w.open;
    });
    if (!exists) {
        return std::nullopt;
    }
    CdpSessionHandle handle;
    const std::string rtag = compute_run_tag_hex(config_.worktree_id, config_.application_run_id);
    handle.cdp_session_id = "cdps_" + rtag + "_g" + std::to_string(process_generation_) + "_" +
                            std::to_string(next_session_seq_++);
    if (handle.cdp_session_id == config_.application_run_id) {
        handle.cdp_session_id += "_x";
    }
    handle.target_id = std::string(target_id);
    handle.role = (role == "observer") ? "observer" : "controller";
    handle.process_generation = process_generation_;
    handle.attached = true;
    sessions_.push_back(handle);
    return handle;
}

bool DevHostProcess::detach_cdp_session(std::string_view cdp_session_id) {
    auto it = std::find_if(sessions_.begin(), sessions_.end(), [&](const CdpSessionHandle& s) {
        return s.cdp_session_id == cdp_session_id;
    });
    if (it == sessions_.end()) return false;
    sessions_.erase(it);
    return true;
}

size_t DevHostProcess::live_cdp_session_count() const noexcept {
    return sessions_.size();
}

uint64_t DevHostProcess::register_window_callback(std::string_view target_id, WindowCallback cb) {
    if (state_ != DevHostLifecycleState::Starting && state_ != DevHostLifecycleState::Ready) {
        return 0;
    }
    const bool exists = std::any_of(windows_.begin(), windows_.end(), [&](const WindowTarget& w) {
        return w.target_id == target_id && w.open;
    });
    if (!exists || !cb) {
        return 0;
    }
    const uint64_t id = next_callback_id_++;
    callbacks_.push_back(CallbackEntry{
        .id = id,
        .target_id = std::string(target_id),
        .fn = std::move(cb),
    });
    return id;
}

bool DevHostProcess::unregister_window_callback(uint64_t callback_id) {
    auto it = std::find_if(callbacks_.begin(), callbacks_.end(), [&](const CallbackEntry& c) {
        return c.id == callback_id;
    });
    if (it == callbacks_.end()) return false;
    callbacks_.erase(it);
    return true;
}

size_t DevHostProcess::live_callback_count() const noexcept {
    return callbacks_.size();
}

void DevHostProcess::apply_in_place_code_epoch(std::string new_source_revision,
                                               std::string new_build_identity,
                                               std::string new_resource_path) {
    if (!new_source_revision.empty()) config_.source_revision = std::move(new_source_revision);
    if (!new_build_identity.empty()) config_.build_identity = std::move(new_build_identity);
    if (!new_resource_path.empty()) config_.resource_path = std::move(new_resource_path);
    if (adapter_) {
        const std::string payload = config_.source_revision + "\n" + config_.build_identity + "\n" + config_.resource_path;
        for (const auto& w : windows_) {
            if (w.open) {
                std::string ignored;
                (void)adapter_->dispatch_window_action(w.target_id, "scene.sync_code_epoch", payload, ignored);
            }
        }
    }
    code_epoch_ += 1;
    state_revision_ += 1;
    frame_id_ += 1;
}

HostDispatchResult DevHostProcess::dispatch_message(const HostMessageEnvelope& envelope) {
    if (state_ != DevHostLifecycleState::Ready) {
        return HostDispatchResult{
            .ok = false,
            .cdp_error_code = kCdpErrStaleTargetOrSession,
            .error_code = "STALE_TARGET_OR_SESSION",
            .message = "host process is not ready",
            .state_revision = state_revision_,
            .frame_id = frame_id_,
        };
    }
    if (!envelope.application_run_id.empty() &&
        envelope.application_run_id != config_.application_run_id) {
        return HostDispatchResult{
            .ok = false,
            .cdp_error_code = kCdpErrStaleTargetOrSession,
            .error_code = "STALE_TARGET_OR_SESSION",
            .message = "application_run_id belongs to a retired process",
            .state_revision = state_revision_,
            .frame_id = frame_id_,
        };
    }
    if (envelope.process_generation != 0 &&
        envelope.process_generation != process_generation_) {
        return HostDispatchResult{
            .ok = false,
            .cdp_error_code = kCdpErrStaleTargetOrSession,
            .error_code = "STALE_TARGET_OR_SESSION",
            .message = "process_generation mismatch",
            .state_revision = state_revision_,
            .frame_id = frame_id_,
        };
    }

    const bool target_live = std::any_of(windows_.begin(), windows_.end(),
                                         [&](const WindowTarget& w) {
                                             return w.target_id == envelope.target_id && w.open;
                                         });
    if (!target_live) {
        return HostDispatchResult{
            .ok = false,
            .cdp_error_code = kCdpErrStaleTargetOrSession,
            .error_code = "STALE_TARGET_OR_SESSION",
            .message = "target_id is closed or from a previous generation",
            .state_revision = state_revision_,
            .frame_id = frame_id_,
        };
    }

    if (!envelope.cdp_session_id.empty()) {
        const bool session_live = std::any_of(sessions_.begin(), sessions_.end(),
                                              [&](const CdpSessionHandle& s) {
                                                  return s.cdp_session_id == envelope.cdp_session_id &&
                                                         s.target_id == envelope.target_id &&
                                                         s.attached;
                                              });
        if (!session_live) {
            return HostDispatchResult{
                .ok = false,
                .cdp_error_code = kCdpErrStaleTargetOrSession,
                .error_code = "STALE_TARGET_OR_SESSION",
                .message = "cdp_session_id is detached or stale",
                .state_revision = state_revision_,
                .frame_id = frame_id_,
            };
        }
    }

    // Explicitly reject unverified background capture/input methods with protocol error.
    if (envelope.method == "background.capture" || envelope.method == "background.input") {
        const std::string_view cap = (envelope.method == "background.capture")
                                         ? "background_non_intrusive_capture"
                                         : "background_non_intrusive_input";
        if (!capabilities_.is_background_non_intrusive(cap)) {
            return HostDispatchResult{
                .ok = false,
                .cdp_error_code = kCdpErrCapabilityUnsupported,
                .error_code = "CAPABILITY_UNSUPPORTED",
                .message = "background capability not verified (pending KOV-605)",
                .state_revision = state_revision_,
                .frame_id = frame_id_,
            };
        }
    }

    std::string detail;
    if (!adapter_->dispatch_window_action(envelope.target_id, envelope.method,
                                          envelope.payload, detail)) {
        return HostDispatchResult{
            .ok = false,
            .cdp_error_code = kCdpErrMethodNotSupported,
            .error_code = "METHOD_NOT_SUPPORTED",
            .message = detail.empty() ? "unsupported method" : detail,
            .state_revision = state_revision_,
            .frame_id = frame_id_,
        };
    }

    state_revision_ += 1;
    frame_id_ += 1;

    // Snapshot callbacks for this target before invoking so mutations cannot invalidate iteration.
    std::vector<WindowCallback> to_notify;
    for (const auto& cb : callbacks_) {
        if (cb.target_id == envelope.target_id && cb.fn) {
            to_notify.push_back(cb.fn);
        }
    }
    for (const auto& fn : to_notify) {
        fn(envelope.method);
    }

    return HostDispatchResult{
        .ok = true,
        .cdp_error_code = 0,
        .error_code = "",
        .message = std::move(detail),
        .state_revision = state_revision_,
        .frame_id = frame_id_,
    };
}

MinimalDevAppSnapshot DevHostProcess::app_snapshot(std::string_view target_id) const {
    return adapter_ ? adapter_->app_snapshot(target_id) : MinimalDevAppSnapshot{};
}

std::vector<DevSceneNodeSnapshot> DevHostProcess::inspect_scene_nodes(
    std::string_view target_id) const {
    return adapter_ ? adapter_->inspect_scene_nodes(target_id)
                    : std::vector<DevSceneNodeSnapshot>{};
}

std::string DevHostProcess::manifest_json() const {
    std::string out;
    out.reserve(1536);
    out += "{";
    out += "\"schema\":\"kova.ui.dev_session_manifest.v1\",";
    out += "\"identity\":{";
    out += "\"worktree_id\":";
    append_json_escaped(out, config_.worktree_id);
    out += ",\"worktree_root\":";
    append_json_escaped(out, config_.worktree_root);
    out += ",\"application_run_id\":";
    append_json_escaped(out, config_.application_run_id);
    out += ",\"source_revision\":";
    append_json_escaped(out, config_.source_revision);
    out += ",\"build_identity\":";
    append_json_escaped(out, config_.build_identity);
    out += ",\"code_epoch\":" + std::to_string(code_epoch_);
    out += ",\"state_revision\":" + std::to_string(state_revision_);
    out += ",\"frame_id\":" + std::to_string(frame_id_);
    out += ",\"targets\":[";
    for (size_t i = 0; i < windows_.size(); ++i) {
        if (i > 0) out += ",";
        const auto& w = windows_[i];
        out += "{\"target_id\":";
        append_json_escaped(out, w.target_id);
        out += ",\"window_title\":";
        append_json_escaped(out, w.window_title);
        out += ",\"target_type\":";
        append_json_escaped(out, to_string(w.kind));
        out += ",\"cdp_sessions\":[";
        bool first_s = true;
        for (const auto& s : sessions_) {
            if (s.target_id != w.target_id || !s.attached) continue;
            if (!first_s) out += ",";
            first_s = false;
            out += "{\"cdp_session_id\":";
            append_json_escaped(out, s.cdp_session_id);
            out += ",\"role\":";
            append_json_escaped(out, s.role);
            out += "}";
        }
        out += "]}";
    }
    out += "]},\"host\":{";
    out += "\"product\":";
    append_json_escaped(out, capabilities_.product);
    out += ",\"protocol_version\":";
    append_json_escaped(out, capabilities_.protocol_version);
    out += ",\"backend\":";
    append_json_escaped(out, capabilities_.backend);
    out += ",\"capture_scope\":";
    append_json_escaped(out, capabilities_.capture_scope);
    out += ",\"graphics_session_dependency\":";
    append_json_escaped(out, to_string(capabilities_.graphics_session_dependency));
    out += ",\"input_delivery_mode\":";
    append_json_escaped(out, capabilities_.input_delivery_mode);
    out += "},\"endpoint\":{";
    out += "\"bind_verified\":";
    out += config_.endpoint_bind_verified ? "true" : "false";
    out += ",\"host\":";
    append_json_escaped(out, config_.endpoint_host);
    out += ",\"port\":" + std::to_string(config_.endpoint_port);
    const std::string base_http =
        "http://" + config_.endpoint_host + ":" + std::to_string(config_.endpoint_port);
    const std::string base_ws = "ws://" + config_.endpoint_host + ":" +
                                std::to_string(config_.endpoint_port) + "/devtools/browser/" +
                                config_.application_run_id;
    out += ",\"http_discovery_url\":";
    append_json_escaped(out, base_http);
    out += ",\"ws_browser_url\":";
    append_json_escaped(out, base_ws);
    out += "},\"process\":{";
    out += "\"pid\":" + std::to_string(config_.pid > 0 ? config_.pid : 1);
    out += ",\"start_time_ns\":" +
           std::to_string(config_.start_time_ns > 0 ? config_.start_time_ns : 1);
    out += ",\"run_token\":";
    append_json_escaped(out, config_.run_token);
    out += ",\"profile_dir\":";
    append_json_escaped(out, config_.profile_dir);
    out += "},\"capabilities_ref\":\"kova.ui.cdp_capabilities.v1\",";
    out += "\"full_browser_compatible\":false}";
    return out;
}

// --- DevSession ---

DevSession::DevSession(std::string worktree_id,
                       std::string worktree_root,
                       std::string app_name,
                       AdapterFactory adapter_factory)
    : worktree_id_(std::move(worktree_id)),
      worktree_root_(std::move(worktree_root)),
      app_name_(std::move(app_name)),
      adapter_factory_(std::move(adapter_factory)) {}

DevSession::~DevSession() {
    shutdown();
}

bool DevSession::launch(DevHostLaunchConfig config, std::string* error_out) {
    if (active_) {
        if (error_out) *error_out = "process_already_active_use_restart";
        return false;
    }
    config.worktree_id = worktree_id_;
    config.worktree_root = worktree_root_;
    if (config.app_name.empty()) {
        config.app_name = app_name_;
    }
    generation_ += 1;
    if (config.application_run_id.empty()) {
        config.application_run_id = "run_gen" + std::to_string(generation_) + "_" + worktree_id_.substr(0, 8);
    }

    auto adapter = adapter_factory_ ? adapter_factory_() : std::make_unique<HeadlessDevHostAdapter>(false);
    auto proc = std::make_unique<DevHostProcess>(std::move(config), generation_, std::move(adapter));
    if (!proc->start(error_out)) {
        if (!proc->config().application_run_id.empty()) {
            retired_run_ids_.insert(proc->config().application_run_id);
        }
        proc->shutdown();
        return false;
    }
    proc->mark_ready();
    active_ = std::move(proc);
    return true;
}

bool DevSession::restart(DevHostLaunchConfig new_config, std::string* error_out) {
    if (active_) {
        retired_run_ids_.insert(active_->config().application_run_id);
        active_->shutdown();
        active_.reset();
    }
    restart_count_ += 1;
    return launch(std::move(new_config), error_out);
}

void DevSession::shutdown() {
    if (active_) {
        retired_run_ids_.insert(active_->config().application_run_id);
        active_->shutdown();
        active_.reset();
    }
}

HostDispatchResult DevSession::dispatch(const HostMessageEnvelope& envelope) {
    if (!active_) {
        return HostDispatchResult{
            .ok = false,
            .cdp_error_code = kCdpErrStaleTargetOrSession,
            .error_code = "STALE_TARGET_OR_SESSION",
            .message = "no active dev host process",
        };
    }
    if (!envelope.application_run_id.empty() &&
        is_retired_run_id(envelope.application_run_id)) {
        return HostDispatchResult{
            .ok = false,
            .cdp_error_code = kCdpErrStaleTargetOrSession,
            .error_code = "STALE_TARGET_OR_SESSION",
            .message = "message targets a retired application_run_id",
            .state_revision = active_->state_revision(),
            .frame_id = active_->frame_id(),
        };
    }
    return active_->dispatch_message(envelope);
}

bool DevSession::is_retired_run_id(std::string_view run_id) const {
    return retired_run_ids_.contains(std::string(run_id));
}

} // namespace kova::dev
