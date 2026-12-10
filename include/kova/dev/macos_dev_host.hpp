#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kova::dev {

enum class DevHostLifecycleState : uint8_t {
    Created = 0,
    Starting = 1,
    Ready = 2,
    Failed = 3,
    Stopping = 4,
    Exited = 5,
};

enum class CapabilityStatus : uint8_t {
    Supported = 0,
    Partial = 1,
    Unsupported = 2,
    Unimplemented = 3,
};

enum class WindowKind : uint8_t {
    NativeWindow = 0,
    NativePopup = 1,
    CanvasSurface = 2,
};

enum class GraphicsSessionDependency : uint8_t {
    WindowServerRequired = 0,
    DisplayServerRequired = 1,
    HeadlessVirtualFb = 2,
    None = 3,
};

[[nodiscard]] std::string_view to_string(DevHostLifecycleState state) noexcept;
[[nodiscard]] std::string_view to_string(CapabilityStatus status) noexcept;
[[nodiscard]] std::string_view to_string(WindowKind kind) noexcept;
[[nodiscard]] std::string_view to_string(GraphicsSessionDependency dep) noexcept;

struct GraphicsSessionProbe {
    bool is_macos_platform = false;
    bool window_server_available = false;
    std::string detail;
};

struct DevHostCapabilityEntry {
    std::string name;
    CapabilityStatus status = CapabilityStatus::Unsupported;
    bool background_non_intrusive = false;
    std::string fallback;
    std::string reason;
};

struct DevHostCapabilityManifest {
    std::string schema = "kova.ui.cdp_capabilities.v1";
    std::string product = "KovaUI/0.4.5-dev";
    std::string protocol_version = "1.3";
    std::string backend = "macos_appkit";
    std::string capture_scope = "window";
    GraphicsSessionDependency graphics_session_dependency =
        GraphicsSessionDependency::WindowServerRequired;
    std::string input_delivery_mode = "hybrid_explicit";
    bool full_browser_compatible = false;
    std::string unknown_capability_policy = "unsupported";
    GraphicsSessionProbe graphics_probe{};
    std::vector<DevHostCapabilityEntry> capabilities;

    [[nodiscard]] static DevHostCapabilityManifest conservative_macos(
        const GraphicsSessionProbe& probe);
    [[nodiscard]] static DevHostCapabilityManifest conservative_gtk4(
        const GraphicsSessionProbe& probe);
    [[nodiscard]] static DevHostCapabilityManifest headless_harness(
        const GraphicsSessionProbe& probe = {});

    [[nodiscard]] CapabilityStatus query_capability(std::string_view name) const noexcept;
    [[nodiscard]] bool is_background_non_intrusive(std::string_view name) const noexcept;
    [[nodiscard]] std::optional<DevHostCapabilityEntry> find_capability(
        std::string_view name) const;
    [[nodiscard]] std::string to_json() const;
    [[nodiscard]] std::string to_cdp_capabilities_json() const;
};

struct DevHostLaunchConfig {
    std::string worktree_id;
    std::string worktree_root;
    std::string app_name = "KovaDevApp";
    std::string application_run_id;
    std::string source_revision = "0000000";
    std::string build_identity = "bld_0000000000000000";
    std::string resource_path;
    std::string profile_dir;
    std::string prefs_dir;
    std::string logs_dir;
    std::string screenshots_dir;
    std::string ipc_dir;
    std::string manifest_path;
    std::string endpoint_host = "127.0.0.1";
    uint16_t endpoint_port = 0;
    bool endpoint_bind_verified = false;
    std::string run_token;
    int64_t pid = 0;
    int64_t start_time_ns = 1;
    bool non_activating_panel = true;
    uint32_t window_width = 720;
    uint32_t window_height = 520;
};

struct WindowTarget {
    std::string target_id;
    std::string window_title;
    WindowKind kind = WindowKind::NativeWindow;
    uint64_t process_generation = 0;
    bool open = false;
};

struct CdpSessionHandle {
    std::string cdp_session_id;
    std::string target_id;
    std::string role = "controller";
    uint64_t process_generation = 0;
    bool attached = false;
};

struct HostMessageEnvelope {
    std::string application_run_id;
    std::string target_id;
    std::string cdp_session_id;
    uint64_t process_generation = 0;
    std::string method;
    std::string payload;
};

struct HostDispatchResult {
    bool ok = false;
    int cdp_error_code = 0;
    std::string error_code;
    std::string message;
    uint64_t state_revision = 0;
    uint64_t frame_id = 0;
};

struct DevSourceProvenance {
    bool resolved = false;
    std::string relative_file;
    uint32_t line = 0;
    uint32_t column = 0;
    std::string build_source_revision;
    std::string build_identity;
    std::string frozen_snippet;
};

struct DevSceneNodeSnapshot {
    uint32_t slot_id = 0;
    uint32_t node_generation = 1;
    int64_t backend_node_id = 0;
    int64_t parent_backend_node_id = 0;
    std::vector<int64_t> child_backend_node_ids;
    std::string primitive;
    std::string role;
    std::string name;
    std::string value;
    std::string template_id;
    std::string instance_id;
    std::string native_peer_id;
    bool enabled = true;
    bool focused = false;
    bool clips_children = false;
    float local_x = 0.0f;
    float local_y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float scroll_x = 0.0f;
    float scroll_y = 0.0f;
    DevSourceProvenance provenance;
};

struct MinimalDevAppSnapshot {
    uint64_t button_clicks = 0;
    std::string input_text;
    uint32_t selection_start = 0;
    uint32_t selection_end = 0;
    std::vector<std::string> scroll_items;
    float scroll_y = 0.0f;
    bool popup_open = false;
    std::string loaded_resource_label;
    std::string header_override;
    std::string button_label_override;
    std::string prepended_banner_text;
    float button_width = 180.0f;
};

// Formal host adapter interface replacing temporary research adapters.
class NativeDevHostAdapter {
public:
    virtual ~NativeDevHostAdapter() = default;

    [[nodiscard]] virtual std::string_view backend_name() const noexcept = 0;
    [[nodiscard]] virtual GraphicsSessionProbe probe_graphics_session() const = 0;
    [[nodiscard]] virtual DevHostCapabilityManifest build_capabilities(
        const GraphicsSessionProbe& probe) const = 0;

    virtual bool open_native_window(const WindowTarget& target,
                                    const DevHostLaunchConfig& config) = 0;
    virtual bool close_native_window(std::string_view target_id) = 0;
    virtual bool dispatch_window_action(std::string_view target_id,
                                        std::string_view action,
                                        std::string_view payload,
                                        std::string& out_detail) = 0;
    virtual void teardown_all() = 0;

    [[nodiscard]] virtual size_t live_native_window_count() const noexcept = 0;
    [[nodiscard]] virtual MinimalDevAppSnapshot app_snapshot(
        std::string_view target_id) const = 0;
    [[nodiscard]] virtual std::vector<DevSceneNodeSnapshot> inspect_scene_nodes(
        std::string_view target_id) const {
        (void)target_id;
        return {};
    }
};

// Portable headless adapter used on non-macOS hosts and lifecycle tests.
class HeadlessDevHostAdapter final : public NativeDevHostAdapter {
public:
    explicit HeadlessDevHostAdapter(bool simulate_window_server = false);
    ~HeadlessDevHostAdapter() override;

    [[nodiscard]] std::string_view backend_name() const noexcept override;
    [[nodiscard]] GraphicsSessionProbe probe_graphics_session() const override;
    [[nodiscard]] DevHostCapabilityManifest build_capabilities(
        const GraphicsSessionProbe& probe) const override;

    bool open_native_window(const WindowTarget& target,
                            const DevHostLaunchConfig& config) override;
    bool close_native_window(std::string_view target_id) override;
    bool dispatch_window_action(std::string_view target_id,
                                std::string_view action,
                                std::string_view payload,
                                std::string& out_detail) override;
    void teardown_all() override;

    [[nodiscard]] size_t live_native_window_count() const noexcept override;
    [[nodiscard]] MinimalDevAppSnapshot app_snapshot(
        std::string_view target_id) const override;

private:
    bool simulate_window_server_ = false;
    std::unordered_map<std::string, MinimalDevAppSnapshot> windows_;
};

#ifdef __APPLE__
// Real macOS AppKit dev host adapter backed by MacOsNativeHost.
[[nodiscard]] std::unique_ptr<NativeDevHostAdapter> create_macos_appkit_dev_host_adapter();
#endif

// Linux/GTK4 native dev host adapter backed by Gtk4NativeHost.
[[nodiscard]] std::unique_ptr<NativeDevHostAdapter> create_gtk4_dev_host_adapter();

// Single restartable host process instance with strict generation & handle lifecycle.
class DevHostProcess {
public:
    using LifecycleCallback = std::function<void(DevHostLifecycleState)>;
    using WindowCallback = std::function<void(std::string_view event)>;

    DevHostProcess(DevHostLaunchConfig config,
                   uint64_t process_generation,
                   std::unique_ptr<NativeDevHostAdapter> adapter);
    ~DevHostProcess();

    DevHostProcess(const DevHostProcess&) = delete;
    DevHostProcess& operator=(const DevHostProcess&) = delete;

    bool start(std::string* error_out = nullptr);
    bool mark_ready();
    void mark_failed(std::string reason);
    void shutdown();

    [[nodiscard]] DevHostLifecycleState state() const noexcept { return state_; }
    [[nodiscard]] const std::string& failure_reason() const noexcept { return failure_reason_; }
    [[nodiscard]] uint64_t process_generation() const noexcept { return process_generation_; }
    [[nodiscard]] uint64_t code_epoch() const noexcept { return code_epoch_; }
    [[nodiscard]] uint64_t state_revision() const noexcept { return state_revision_; }
    [[nodiscard]] uint64_t frame_id() const noexcept { return frame_id_; }
    [[nodiscard]] const DevHostLaunchConfig& config() const noexcept { return config_; }
    [[nodiscard]] const DevHostCapabilityManifest& capabilities() const noexcept {
        return capabilities_;
    }

    std::optional<WindowTarget> open_window(std::string title,
                                            WindowKind kind = WindowKind::NativeWindow);
    bool close_window(std::string_view target_id);
    [[nodiscard]] std::vector<WindowTarget> live_windows() const;
    [[nodiscard]] size_t live_window_count() const noexcept;
    [[nodiscard]] size_t live_native_window_count() const noexcept;

    std::optional<CdpSessionHandle> attach_cdp_session(std::string_view target_id,
                                                       std::string role = "controller");
    bool detach_cdp_session(std::string_view cdp_session_id);
    [[nodiscard]] size_t live_cdp_session_count() const noexcept;

    uint64_t register_window_callback(std::string_view target_id, WindowCallback cb);
    bool unregister_window_callback(uint64_t callback_id);
    [[nodiscard]] size_t live_callback_count() const noexcept;

    void apply_in_place_code_epoch(std::string new_source_revision,
                                   std::string new_build_identity,
                                   std::string new_resource_path = {});
    HostDispatchResult dispatch_message(const HostMessageEnvelope& envelope);
    [[nodiscard]] MinimalDevAppSnapshot app_snapshot(std::string_view target_id) const;
    [[nodiscard]] std::vector<DevSceneNodeSnapshot> inspect_scene_nodes(
        std::string_view target_id) const;
    [[nodiscard]] std::string manifest_json() const;

private:
    struct CallbackEntry {
        uint64_t id = 0;
        std::string target_id;
        WindowCallback fn;
    };

    void teardown_resources_locked();

    DevHostLaunchConfig config_;
    uint64_t process_generation_ = 1;
    uint64_t code_epoch_ = 1;
    uint64_t state_revision_ = 0;
    uint64_t frame_id_ = 0;
    DevHostLifecycleState state_ = DevHostLifecycleState::Created;
    std::string failure_reason_;

    std::unique_ptr<NativeDevHostAdapter> adapter_;
    DevHostCapabilityManifest capabilities_;

    uint64_t next_window_seq_ = 1;
    uint64_t next_session_seq_ = 1;
    uint64_t next_callback_id_ = 1;

    std::vector<WindowTarget> windows_;
    std::vector<CdpSessionHandle> sessions_;
    std::vector<CallbackEntry> callbacks_;
};

// Long-lived development session managing restartable DevHostProcess generations.
class DevSession {
public:
    using AdapterFactory = std::function<std::unique_ptr<NativeDevHostAdapter>()>;

    DevSession(std::string worktree_id,
               std::string worktree_root,
               std::string app_name,
               AdapterFactory adapter_factory);
    ~DevSession();

    DevSession(const DevSession&) = delete;
    DevSession& operator=(const DevSession&) = delete;

    bool launch(DevHostLaunchConfig config, std::string* error_out = nullptr);
    bool restart(DevHostLaunchConfig new_config, std::string* error_out = nullptr);
    void shutdown();

    HostDispatchResult dispatch(const HostMessageEnvelope& envelope);

    [[nodiscard]] DevHostProcess* active_process() noexcept { return active_.get(); }
    [[nodiscard]] const DevHostProcess* active_process() const noexcept { return active_.get(); }
    [[nodiscard]] uint64_t current_generation() const noexcept { return generation_; }
    [[nodiscard]] uint64_t restart_count() const noexcept { return restart_count_; }
    [[nodiscard]] const std::string& worktree_id() const noexcept { return worktree_id_; }
    [[nodiscard]] const std::string& worktree_root() const noexcept { return worktree_root_; }
    [[nodiscard]] const std::string& app_name() const noexcept { return app_name_; }
    [[nodiscard]] bool is_retired_run_id(std::string_view run_id) const;

private:
    std::string worktree_id_;
    std::string worktree_root_;
    std::string app_name_;
    AdapterFactory adapter_factory_;

    uint64_t generation_ = 0;
    uint64_t restart_count_ = 0;
    std::unique_ptr<DevHostProcess> active_;
    std::unordered_set<std::string> retired_run_ids_;
};

} // namespace kova::dev
