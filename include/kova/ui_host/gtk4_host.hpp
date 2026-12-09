#pragma once

#include "kova/ui/agent_bridge.hpp"
#include "kova/ui/layout_pipeline.hpp"
#include "kova/ui/gpu_view.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

struct _GtkWidget;
struct _GtkGLArea;
struct _GtkIMContext;
struct _GskRenderNode;
struct _GdkTexture;
struct _GDBusConnection;

namespace kova::ui { struct TextInputClient; }

namespace kova::ui_host {

using ui::Composite;
using ui::MountBatch;
using ui::NodeId;
using ui::Paint;
using ui::Rect;
using ui::Role;
using ui::Viewport;
using view_backend::DirtyTier;
using view_backend::PrimitiveKind;

// Host-only properties are applied after the corresponding CreateNode has
// been replayed. The MountBatch ABI intentionally has no platform string slot.
struct LinuxProps {
    std::string gtk_css_class;
    bool tabular_nums = false;
};

using AccessibleRole = Role;

[[nodiscard]] AccessibleRole accessible_role_for(Role role) noexcept;
[[nodiscard]] std::string_view accessible_role_name(AccessibleRole role) noexcept;
[[nodiscard]] std::string_view atspi_role_name(AccessibleRole role) noexcept;
[[nodiscard]] std::string_view primitive_name(PrimitiveKind primitive) noexcept;

// Returns a trimmed CSS identifier, or nullopt when the token is not safe for
// gtk_widget_add_css_class(). The accepted grammar is
// [A-Za-z_][A-Za-z0-9_-]* with a host limit of 64 bytes.
[[nodiscard]] std::optional<std::string> sanitize_gtk_css_class(std::string_view text);

struct TextMeasurement {
    float width = 0;
    float height = 0;
    uint32_t lines = 0;
};

struct Gtk4PreparedText {
    struct Glyph {
        uint32_t index;
        int advance, x_offset, y_offset; // Pango units
        bool cluster_start, color;
    };

    struct Run {
        std::string font; // Pango's in-process serialized font identity
        float x, baseline;
        std::vector<Glyph> glyphs;
    };

    TextMeasurement measurement;
    std::vector<Run> runs;
};

struct Gtk4DmabufPlane {
    int fd = -1;
    uint32_t stride = 0;
    uint32_t offset = 0;
};

struct Gtk4DmabufFrame {
    uint32_t fourcc = 0;
    uint64_t modifier = 0;
    std::vector<Gtk4DmabufPlane> planes;
    std::shared_ptr<const void> owner;
    bool premultiplied = true;
};

struct Gtk4MemoryFrame {
    std::span<const std::byte> rgba;
    size_t stride = 0;
    std::shared_ptr<const void> owner;
    bool premultiplied = true;
};

struct Gtk4GpuFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    std::optional<Gtk4DmabufFrame> dmabuf;
    std::optional<Gtk4MemoryFrame> memory;
};

enum class Gtk4GpuBacking { Unavailable, Dmabuf, Memory };

struct Gtk4GpuSurface {
    uint64_t frame = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool requested_dmabuf = false;
    Gtk4GpuBacking backing = Gtk4GpuBacking::Unavailable;
};

enum class Gtk4PortalStatus { Success, Cancelled, Unavailable, Error };
enum class Gtk4FileDialogMode { Open, OpenMultiple, Save, SelectFolder };

struct Gtk4FileDialogRequest {
    Gtk4FileDialogMode mode = Gtk4FileDialogMode::Open;
    std::string title;
    std::string initial_folder_uri;
    std::string suggested_name;
};

struct Gtk4FileDialogResult {
    Gtk4PortalStatus status = Gtk4PortalStatus::Unavailable;
    std::vector<std::string> uris;
    std::string error;
};
using Gtk4FileDialogCompletion = std::function<void(Gtk4FileDialogResult)>;
using Gtk4PortalValue = std::variant<bool, int32_t, uint32_t, double, std::string, std::array<double, 3>>;

struct Gtk4PortalSettings {
    Gtk4PortalStatus status = Gtk4PortalStatus::Unavailable;
    std::map<std::string, Gtk4PortalValue, std::less<>> values;
    std::string error;
};

enum class Gtk4ColorScheme { NoPreference, Dark, Light };

struct Gtk4Appearance {
    Gtk4ColorScheme color_scheme = Gtk4ColorScheme::NoPreference;
    std::optional<std::array<double, 3>> accent_color;
    bool high_contrast = false;
    bool reduced_motion = false;
};

class Gtk4PortalBackend {
public:
    virtual ~Gtk4PortalBackend() = default;
    virtual void choose_file(Gtk4FileDialogRequest request, _GtkWidget* parent,
                             Gtk4FileDialogCompletion completion) = 0;
    [[nodiscard]] virtual Gtk4PortalSettings read_settings(std::string_view name_space) = 0;
};

#if defined(KOVA_HAVE_GTK4)
// Returns an owned render node, or null for text with no visible glyphs.
[[nodiscard]] _GskRenderNode* gtk4_text_render_node(const Gtk4PreparedText& text, uint32_t rgba);
// The backend retains an injected connection. The default uses the session bus.
[[nodiscard]] std::shared_ptr<Gtk4PortalBackend> make_gtk4_portal_backend(
    _GDBusConnection* connection = nullptr);
#endif

// Portable mirror of the state materialized by the GTK backend. Bounds are
// parent-local, exactly like RetainedNode::bounds in LayoutPipeline.
struct HostNode {
    NodeId id = ui::kNoNode;
    NodeId parent = ui::kNoNode;
    std::vector<NodeId> children;
    PrimitiveKind primitive = PrimitiveKind::View;
    Role role = Role::None;
    std::string name;
    std::string text;
    std::vector<ui::TextSpanRun> text_spans;
    Rect bounds{};
    float border_width = 0;
    Composite composite{1, 0, 0, 1, 0, 0, 1, 0, 0};
    Paint paint{};
    uint32_t font_token = 0;
    float font_size = 14;
    uint8_t boundary_flags = 0;
    bool repaint_boundary = false;
    NodeId repaint_layer = ui::kNoNode;
    uint64_t gsk_render_node_id = 0;
    uint64_t paint_revision = 0;
    uint64_t composite_revision = 0;
    std::string gtk_css_class;
    bool tabular_nums = false;
    TextMeasurement text_measurement;
    ui::AccessibilityMetadata accessibility;
};

struct GskLayer {
    NodeId boundary = ui::kNoNode;
    NodeId parent_layer = ui::kNoNode;
    uint64_t render_node_id = 0;
    uint64_t generation = 1;
    uint64_t invalidations = 0;
    size_t nodes = 0;
};

struct AccessibilityNode {
    NodeId id = ui::kNoNode;
    AccessibleRole role = AccessibleRole::None;
    std::string name;
    Rect bounds{};
    std::vector<AccessibilityNode> children;
    ui::AccessibilityMetadata metadata;
    std::vector<ui::ProjectedAccessNode> fragments;
};

struct HostStats {
    uint64_t batches = 0;
    uint64_t ops = 0;
    std::array<uint64_t, 4> dirty_ops{};
    uint64_t creates = 0;
    uint64_t removes = 0;
    uint64_t moves = 0;
    uint64_t bounds = 0;
    uint64_t texts = 0;
    uint64_t paints = 0;
    uint64_t repaint_layers = 0;
    uint64_t composites = 0;
    uint64_t css_updates = 0;
    uint64_t gsk_nodes_created = 0;
    uint64_t gsk_reuses = 0;
    uint64_t gsk_invalidations = 0;
    uint64_t frame_steps = 0;
};

struct Gtk4MemorySurface final : ui::GpuSurface {
    // Premultiplied BGRA8, with stride measured in bytes.
    std::vector<std::byte> bytes;
    size_t stride = 0;
};

struct Gtk4DmaBufPlane {
    int fd = -1;
    uint32_t stride = 0;
    uint32_t offset = 0;
};

struct Gtk4DmaBufSurface final : ui::GpuSurface {
    uint32_t fourcc = 0;
    uint64_t modifier = 0x00ffffffffffffff; // DRM_FORMAT_MOD_INVALID
    std::vector<Gtk4DmaBufPlane> planes;
    bool premultiplied = true;
    // Owns the FDs and keeps them open until GTK releases the texture.
    std::shared_ptr<const void> storage;
    std::shared_ptr<const Gtk4MemorySurface> fallback;
};

class Gtk4GlSurface : public ui::GpuSurface {
public:
    // Present the prepared frame with the GtkGLArea context and framebuffer
    // current. This callback runs on the UI thread and must not wait for the
    // render thread.
    virtual bool present(_GtkGLArea* area) const noexcept = 0;
};

enum class Gtk4GpuPresentation { Texture, GlArea };

#if defined(KOVA_HAVE_GTK4)
[[nodiscard]] _GtkWidget* gtk4_view(ui::HatchView<ui::Gtk4View> view) noexcept;
#endif

class Gtk4NativeHost {
public:
    explicit Gtk4NativeHost(Viewport viewport = {1280, 800});
    ~Gtk4NativeHost();
    Gtk4NativeHost(const Gtk4NativeHost&) = delete;
    Gtk4NativeHost& operator=(const Gtk4NativeHost&) = delete;
    Gtk4NativeHost(Gtk4NativeHost&&) noexcept;
    Gtk4NativeHost& operator=(Gtk4NativeHost&&) noexcept;

    // Replays one sealed frame. All strings are copied before returning; the
    // caller may reset or reuse the source FrameArena immediately afterwards.
    void apply_mount_batch(const MountBatch& batch);
    void apply(const MountBatch& batch) { apply_mount_batch(batch); }

    // Apply platform-specific props only while the node is live. Empty clears;
    // malformed classes are rejected without changing the current class.
    void set_linux_props(NodeId id, const LinuxProps& props);
    [[nodiscard]] const std::string& gtk_css_class(NodeId id) const;

    void resize(Viewport viewport);
    [[nodiscard]] Viewport viewport() const noexcept;
    [[nodiscard]] NodeId root() const noexcept;
    [[nodiscard]] bool contains(NodeId id) const noexcept;
    [[nodiscard]] size_t node_count() const noexcept;
    [[nodiscard]] const HostNode& node(NodeId id) const;
    [[nodiscard]] std::optional<HostNode> find_node(NodeId id) const;
    [[nodiscard]] std::vector<NodeId> children(NodeId id) const;
    [[nodiscard]] std::vector<NodeId> preorder() const;

    [[nodiscard]] const HostStats& stats() const noexcept;
    [[nodiscard]] AccessibilityNode accessibility_tree() const;
    [[nodiscard]] std::string accessibility_tree_json() const;

    // The prompt lives outside the retained tree and leaves keyboard focus
    // on the current editor. A second prompt is rejected while one is pending.
    bool present_confirmation(std::string prompt,
                              std::function<void(ui::AgentDecision)> resolution);
    void resolve_confirmation(ui::AgentDecision decision);
    [[nodiscard]] bool confirmation_visible() const noexcept;
    [[nodiscard]] std::string_view confirmation_prompt() const noexcept;

    // Thread-safe pre-layout. The engine can warm the same cache consumed by
    // apply_mount_batch before handing the batch to the GTK thread.
    [[nodiscard]] std::shared_ptr<const Gtk4PreparedText> prepare_text(
        std::string_view text, uint32_t font_token, float font_size, float width,
        bool tabular_nums = false) const;
    [[nodiscard]] TextMeasurement measure_text(std::string_view text, uint32_t font_token,
                                               float font_size, float width,
                                               bool tabular_nums = false) const;
    [[nodiscard]] TextMeasurement text_measurement(NodeId id) const;

    // The renderer can also report editing state during headless replay.
    // GTK tracks real focus and preedit independently of this guard.
    void set_human_editing(NodeId id, bool focused, bool composing = false);
    [[nodiscard]] bool has_marked_text() const noexcept;
    [[nodiscard]] std::optional<NodeId> focused_editing_node() const noexcept;
    void end_human_editing();
    void flush_deferred_text();
    [[nodiscard]] size_t deferred_text_updates() const noexcept;

    // The surface and the GTK widget share the host UI thread. Bind before or
    // after initialization. Passing nullptr detaches the client.
    bool bind_text_input(NodeId id, std::shared_ptr<const ui::TextInputClient> client);
    bool focus_text_input(NodeId id);
    [[nodiscard]] bool text_input_composing(NodeId id) const;

    // Attaches an external frame to a live Canvas (the GpuView mount primitive).
    // The producer must hand off completed, immutable content. Keep each plane
    // FD and pixel span valid through its owner until the host and renderer
    // release the frame. Supplying memory enables fallback after failed import.
    Gtk4GpuSurface submit_gpu_frame(NodeId id, Gtk4GpuFrame frame);
    void detach_gpu_surface(NodeId id);
    [[nodiscard]] std::optional<Gtk4GpuSurface> gpu_surface(NodeId id) const;

    void set_portal_backend(std::shared_ptr<Gtk4PortalBackend> backend);
    // Native file dialogs use the host window and complete on the GTK thread.
    // Backends may complete inline, including when no chooser is available.
    void choose_file(Gtk4FileDialogRequest request, Gtk4FileDialogCompletion completion);
    // Settings reads perform bounded synchronous D-Bus I/O in the native backend.
    [[nodiscard]] Gtk4PortalSettings read_portal_settings(std::string_view name_space) const;
    [[nodiscard]] Gtk4Appearance portal_appearance() const;

    // Springs advance only through this explicit clock, in fixed 120 Hz steps.
    // Composite scroll offsets apply immediately; transform/opacity animate.
    void advance_frame_clock(std::chrono::nanoseconds elapsed);
    void step_frame_clock();
    [[nodiscard]] Composite presented_composite(NodeId id) const;
    [[nodiscard]] bool springs_animating() const noexcept;

    [[nodiscard]] std::optional<GskLayer> gsk_layer(NodeId boundary) const;
    [[nodiscard]] std::vector<GskLayer> gsk_layers() const;
    [[nodiscard]] uint64_t gsk_render_node_id(NodeId boundary) const;

    void reset() noexcept;

#if defined(KOVA_HAVE_GTK4)
    // Reports user-driven adjustment changes on the GTK thread. Forward these
    // offsets to LayoutPipeline::sync_scroll_offset on the layout thread.
    void set_native_scroll_handler(std::function<void(NodeId, ui::ScrollAxis, float)> handler);
    bool initialize_native(std::string* error = nullptr);
    void shutdown_native() noexcept;
    void present_native();
    [[nodiscard]] bool native_ready() const noexcept;
    [[nodiscard]] _GtkWidget* native_window() const noexcept;
    [[nodiscard]] _GtkWidget* native_root() const noexcept;
    [[nodiscard]] _GtkWidget* native_widget(NodeId id) const noexcept;
    [[nodiscard]] _GtkIMContext* native_input_context(NodeId id) const noexcept;
    [[nodiscard]] ui::Hatch<ui::Gtk4View> hatch(NodeId id = ui::kNoNode);
    // Mount in a Canvas or a node with a native child container. Null detaches and stops
    // the renderer. Texture mode imports DMA-BUF on Linux with GTK 4.14+.
    void set_gpu_view(NodeId id, std::shared_ptr<ui::GpuViewHost> view,
                      Gtk4GpuPresentation presentation = Gtk4GpuPresentation::Texture);
    size_t present_gpu_frames();
    // Borrowed snapshot of a repaint boundary, available after GTK renders it.
    [[nodiscard]] _GskRenderNode* native_render_node(NodeId boundary) const noexcept;
    [[nodiscard]] _GdkTexture* native_gpu_texture(NodeId id) const noexcept;
    [[nodiscard]] unsigned native_accessible_role(NodeId id) const noexcept;
    [[nodiscard]] TextMeasurement native_text_measurement(NodeId id) const;
#endif

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct Gtk4AgentOptions {
    std::function<ui::AgentDecision(std::string_view, const ui::AgentInvocation&)> confirm;
    bool present_non_activating_prompt = true;
    std::function<bool(const ui::AgentInvocation&)> authorize_expect;
};

// Use the trusted view and its sidecar to install semantic bindings. Serialize
// calls on the host thread, which is the GTK thread for a native host.
class Gtk4AgentBridge {
public:
    Gtk4AgentBridge(std::string_view trusted_view_hir, std::string_view sidecar,
                    Gtk4NativeHost* host = nullptr, Gtk4AgentOptions options = {});
    Gtk4AgentBridge(std::span<const uint8_t> trusted_kview,
                    const view_backend::ViewHostRegistry& registry, bool sandbox_mode,
                    std::string_view sidecar, Gtk4NativeHost* host = nullptr,
                    Gtk4AgentOptions options = {});
    ~Gtk4AgentBridge();

    ui::AgentHandle mount(ui::AgentMount mount);
    bool unmount(ui::AgentHandle handle);
    [[nodiscard]] bool is_live(ui::AgentHandle handle) const noexcept;
    void set_host(Gtk4NativeHost* host) noexcept;
    void set_options(Gtk4AgentOptions options);
    [[nodiscard]] std::string accessibility_tree_json() const;
    [[nodiscard]] std::string snapshot();
    [[nodiscard]] std::string query(std::string_view request, std::stop_token cancel = {});
    [[nodiscard]] std::string act(std::string_view request, std::stop_token cancel = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kova::ui_host
