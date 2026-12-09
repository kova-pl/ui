#pragma once

#include "kova/ui/agent_bridge.hpp"
#include "kova/ui/layout_pipeline.hpp"
#include "kova/ui/gpu_view.hpp"
#include "kova/ui/mount_batch.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct IDCompositionVisual;
struct IDXGISwapChain1;
#ifdef _WIN32
struct ITfContextOwner;
#endif

namespace kova::ui { struct TextInputClient; }

namespace kova::ui_host {

using kova::ui::NodeId;
using kova::ui::Rect;
using kova::ui::Role;
using kova::view_backend::DirtyTier;
using kova::view_backend::PrimitiveKind;
using kova::view_backend::PropertyId;

inline constexpr uint32_t kWin32BaseDpi = 96;
inline constexpr uint32_t kWin32RefreshHz = 120;
inline constexpr float kWin32FrameSeconds = 1.0f / static_cast<float>(kWin32RefreshHz);

// These values intentionally match DWM_SYSTEMBACKDROP_TYPE. Keeping the
// contract portable lets the same batch produce the same material request on
// every CI host; the Win32 binding only translates the value to DWM.
enum class WinBackdrop : uint32_t {
    Automatic = 0,
    None = 1,
    Mica = 2,
    Acrylic = 3,
    MicaAlt = 4,
};

[[nodiscard]] constexpr int32_t dwm_system_backdrop_type(WinBackdrop backdrop) noexcept {
    return static_cast<int32_t>(backdrop);
}

[[nodiscard]] constexpr std::string_view win_backdrop_name(WinBackdrop backdrop) noexcept {
    switch (backdrop) {
    case WinBackdrop::Automatic: return "Automatic";
    case WinBackdrop::None: return "None";
    case WinBackdrop::Mica: return "Mica";
    case WinBackdrop::Acrylic: return "Acrylic";
    case WinBackdrop::MicaAlt: return "MicaAlt";
    }
    return "Unknown";
}

enum class Win32Surface : uint8_t {
    View,
    Text,
    Image,
    Scroll,
    VirtualList,
    Input,
    Canvas,
    Overlay,
};

[[nodiscard]] Win32Surface win32_surface(PrimitiveKind primitive) noexcept;
[[nodiscard]] std::string_view win32_surface_name(Win32Surface surface) noexcept;

// UIA has no Heading control type. Headings are Text controls with
// UIA_HeadingLevelPropertyId set; the portable descriptor carries that intent
// so the Win32 provider and replay tests agree.
struct Win32UiaRole {
    int32_t control_type_id = 50033; // UIA_PaneControlTypeId
    std::string_view control_type = "Pane";
    uint8_t heading_level = 0;
    bool operator==(const Win32UiaRole&) const = default;
};

[[nodiscard]] std::string_view win32_role_name(Role role) noexcept;
[[nodiscard]] Win32UiaRole win32_uia_role(Role role) noexcept;

// Decoding replaces malformed UTF-8 with U+FFFD and emits UTF-16 surrogate
// pairs for scalars above the BMP. The result owns all of its storage.
[[nodiscard]] std::u16string utf8_to_utf16(std::string_view utf8);

struct Win32TextSpanSegment {
    uint32_t utf16_begin = 0;
    uint32_t utf16_end = 0;
    uint32_t color = 0;
    uint32_t bg = 0;
    uint32_t flags = 0;
    bool operator==(const Win32TextSpanSegment&) const = default;
};

// Projects UTF-8 byte-offset TextSpanRuns onto UTF-16 code-unit intervals,
// skipping malformed or split-codepoint runs and filling gaps with default_color.
[[nodiscard]] std::vector<Win32TextSpanSegment> resolve_win32_text_spans(
    std::string_view utf8, std::span<const ui::TextSpanRun> spans, uint32_t default_color);

struct Win32Spring {
    float value = 0;
    float velocity = 0;
    float target = 0;
    float stiffness = 220;
    float damping = 26;

    void set_target(float next) noexcept { target = next; }
    [[nodiscard]] bool settled(float epsilon = 1e-4f) const noexcept {
        return std::abs(value - target) <= epsilon && std::abs(velocity) <= epsilon;
    }
};

// Semi-implicit Euler at a fixed step. Returns true once the spring snaps to
// its target, making a 120Hz replay independent of wall-clock scheduling.
[[nodiscard]] bool step_win32_spring(Win32Spring& spring,
                                     float seconds = kWin32FrameSeconds) noexcept;

struct Win32Transition {
    NodeId node_id = kova::ui::kNoNode;
    PropertyId property = PropertyId::Opacity;
    Win32Spring spring;
};

struct Win32ContractNode {
    NodeId id = kova::ui::kNoNode;
    NodeId parent = kova::ui::kNoNode;
    std::vector<NodeId> children;
    std::vector<NodeId> paint_children; // Populated when layout overrides structural paint order.
    uint32_t paint_order = 0;
    uint32_t structural_slot_id = 0;
    uint8_t boundary_flags = 0;
    bool repaint_layer = false;
    PrimitiveKind primitive = PrimitiveKind::View;
    Role role = Role::None;
    ui::AccessibilityMetadata accessibility;
    Win32Surface surface = Win32Surface::View;
    Win32UiaRole uia;
    std::string name;
    std::u16string name_utf16;
    std::string text;
    std::vector<ui::TextSpanRun> text_spans;
    std::u16string text_utf16;
    ui::PreparedTextHandle prepared_text;
    float text_origin_x = 0, text_origin_y = 0;
    float legacy_text_width = -1;
    ui::FontVariantNumeric font_variant_numeric = ui::FontVariantNumeric::Normal;
    bool legacy_text = true;
    uint32_t font_token = 0;
    float font_size = 14;
    float border_width = 0;
    // Parent-local logical bounds, exactly as delivered by SetBounds.
    Rect bounds{};
    // Root-local logical bounds, accumulated through the retained tree.
    Rect world_bounds{};
    // Root-local physical pixels after DPI scaling, with rounded shared edges.
    Rect physical_bounds{};
    KovaMountComposite composite{1, 0, 0, 1, 0, 0, 1, 0, 0};
    KovaMountPaint paint{};
    uint32_t visual_id = 0;
};

struct Win32CompositionVisual {
    uint32_t id = 0;
    NodeId node_id = kova::ui::kNoNode;
    uint32_t parent_visual_id = 0;
    // Device-pixel bounds relative to the nearest composition visual.
    Rect local_bounds{};
    // Device-pixel bounds relative to the window origin.
    Rect device_bounds{};
    float opacity = 1;
};

enum class Win32LayerKind { Direct2D, GpuView, WebView2, OpacityGroup };

struct Win32SurfaceBinding {
    NodeId node_id;
    Win32LayerKind kind;
};

struct Win32Layer {
    Win32LayerKind kind = Win32LayerKind::Direct2D;
    NodeId node_id = kova::ui::kNoNode;
    NodeId parent_group = kova::ui::kNoNode; // Composition root when no group encloses this layer.
    std::vector<NodeId> paint_nodes;
    std::vector<NodeId> overlay_nodes;
    // External content maps its local device pixels into window device pixels.
    std::array<float, 6> transform{1, 0, 0, 1, 0, 0};
    std::optional<Rect> scroll_clip;
    Rect local_clip{};
    float radius = 0;
    float opacity = 1; // Local opacity of an OpacityGroup.
    ui::GpuViewport viewport;
};

// Build a composition tree from nodes in mount pre-order, with parents before
// their children and siblings ordered bottom-to-top.
[[nodiscard]] std::vector<Win32Layer> plan_win32_layers(
    std::span<const Win32ContractNode> nodes, std::span<const Win32SurfaceBinding> surfaces,
    float scale);

// Use a composition swap chain whose renderer has already presented the frame.
#ifdef _WIN32
[[nodiscard]] std::shared_ptr<const ui::GpuSurface> win32_gpu_surface(IDXGISwapChain1* swap_chain);
#endif

// The application creates an ICoreWebView2CompositionController and uses
// put_RootVisualTarget(visual) with local pixel bounds from viewport. A null
// visual detaches the controller. The callback runs on the window thread.
using Win32WebView2Binding = std::function<bool(IDCompositionVisual* visual, ui::GpuViewport viewport)>;

struct Win32FrameStats {
    uint32_t operations = 0;
    std::array<uint32_t, 4> dirty_tier_ops{};
    uint32_t text_updates = 0;
    uint32_t visuals_added = 0;
    uint32_t visuals_removed = 0;
    bool backdrop_changed = false;

    [[nodiscard]] uint32_t dirty_ops(DirtyTier tier) const noexcept {
        return dirty_tier_ops[static_cast<size_t>(tier)];
    }
};

enum class Win32WindowMode { Interactive, Accessory };

// Win32 message/style values shared by the native binding and contract replay.
struct Win32WindowPolicy {
    uint32_t extended_style;
    int mouse_activate_result; // Zero delegates to the normal window procedure.
    [[nodiscard]] constexpr int show_command(int requested) const noexcept {
        return extended_style != 0 && requested != 0 ? 4 : requested; // SW_SHOWNOACTIVATE
    }
};

[[nodiscard]] constexpr Win32WindowPolicy win32_window_policy(Win32WindowMode mode) noexcept {
    if (mode == Win32WindowMode::Accessory) return {0x08000080, 3}; // NOACTIVATE | TOOLWINDOW, MA_NOACTIVATE
    return {0, 0};
}

struct Win32HostOptions {
    std::string title = "Kova";
    uint32_t width = 1280;
    uint32_t height = 800;
    uint32_t dpi = kWin32BaseDpi;
    WinBackdrop backdrop = WinBackdrop::None;
    bool dark_mode = true;
    Win32WindowMode window_mode = Win32WindowMode::Interactive;
};

struct Win32TextEditState {
    bool focused = false;
    bool composing = false;
    // UTF-16 offsets, including a collapsed selection for the caret.
    uint32_t selection_start = 0;
    uint32_t selection_end = 0;
    bool operator==(const Win32TextEditState&) const = default;
};

// Windows shares the verified manifest, semantic tools and controller
// invocation contract with the other hosts.
using Win32AgentBridge = ui::AgentBridge;

class Win32NativeHost {
public:
    explicit Win32NativeHost(Win32HostOptions options = {});
    ~Win32NativeHost();

    Win32NativeHost(const Win32NativeHost&) = delete;
    Win32NativeHost& operator=(const Win32NativeHost&) = delete;
    Win32NativeHost(Win32NativeHost&&) noexcept;
    Win32NativeHost& operator=(Win32NativeHost&&) noexcept;

    // Applies one sealed frame. All slices are copied before this call returns;
    // the host never retains a pointer into the MountBatch.
    void apply(const kova::ui::MountBatch& batch);
    void apply(std::span<const std::byte> bytes);
    void reset();

    void set_dpi(uint32_t dpi);
    [[nodiscard]] uint32_t dpi() const noexcept;
    [[nodiscard]] float dpi_scale() const noexcept;
    [[nodiscard]] float logical_to_physical(float logical) const noexcept;
    [[nodiscard]] float physical_to_logical(float physical) const noexcept;

    void set_backdrop(WinBackdrop backdrop);
    [[nodiscard]] WinBackdrop backdrop() const noexcept;
    [[nodiscard]] int32_t dwm_systembackdrop_type() const noexcept;

    [[nodiscard]] NodeId root() const noexcept;
    [[nodiscard]] std::vector<NodeId> root_ids() const;
    [[nodiscard]] const Win32ContractNode* node(NodeId id) const noexcept;
    // Deterministic pre-order snapshot. Copying it cannot invalidate `node()`.
    [[nodiscard]] std::vector<Win32ContractNode> nodes() const;
    [[nodiscard]] std::span<const Win32CompositionVisual> visuals() const noexcept;
    [[nodiscard]] std::string accessibility_tree_json() const;

    // Mount at the node's paint position, behind its children. Null detaches
    // the surface. A GPU host belongs to a single presentation thread.
    void set_gpu_view(NodeId node, std::shared_ptr<ui::GpuViewHost> view);
    void set_webview2_visual(NodeId node, Win32WebView2Binding binding);
    [[nodiscard]] std::vector<Win32Layer> composition_layers() const;
    // The window or a registered native editor HWND.
    [[nodiscard]] ui::Hatch<ui::Win32View> hatch(NodeId node = kova::ui::kNoNode);

    // Renderer input events and headless replay use the same edit guard. A
    // guarded SetText leaves the human draft intact and retains the latest
    // controller value. That value is reconciled when editing ends, unless a
    // newer committed SetText arrived in the meantime.
    void set_text_edit_state(NodeId node, Win32TextEditState state);
    [[nodiscard]] Win32TextEditState text_edit_state(NodeId node) const;
    [[nodiscard]] bool human_editing(NodeId node) const;

    // Bind a renderer-owned Unicode Edit or Rich Edit child HWND on the host
    // UI thread. The renderer owns placement, input events and HWND lifetime.
    // Pass nullptr to detach before destroying the editor. An optional
    // ITfContext* is retained for the duration of the binding.
    [[nodiscard]] bool bind_native_editor(NodeId node, void* editor, void* tsf_context = nullptr);

    // Attach a custom Canvas or View to the interactive window's input
    // context. kNoNode clears human text focus. Pass nullptr to detach.
    bool bind_text_input(NodeId node, std::shared_ptr<const ui::TextInputClient> client);
    bool focus_text_input(NodeId node);
    [[nodiscard]] bool text_input_composing(NodeId node) const;
#ifdef _WIN32
    // Returns an AddRef'd TSF geometry sink for the focused custom surface.
    // A TSF consumer can register it with ITfSource::AdviseSink. The caller
    // releases its reference on the UI thread.
    [[nodiscard]] ITfContextOwner* text_input_context_owner(NodeId node) const noexcept;
#endif

    // Install one bridge for this host lifetime. Use the host UI thread for
    // the tools and marshal transport requests to it. With no trusted
    // AgentHost::allow callback, Windows presents its own accessory and
    // headless replay denies requests that require approval.
    Win32AgentBridge& install_agent_bridge(std::string_view trusted_view_hir,
                                          std::string_view sidecar, ui::AgentHost callbacks = {});
    Win32AgentBridge& install_agent_bridge(std::span<const uint8_t> trusted_kview,
                                          const view_backend::ViewHostRegistry& registry,
                                          bool sandbox_mode, std::string_view sidecar,
                                          ui::AgentHost callbacks = {});
    [[nodiscard]] Win32AgentBridge* agent_bridge() noexcept;

    // These bindings retire alongside their MountBatch nodes. Rekeying a
    // retained native node requires unmounting its previous binding first.
    // Register semantic-only instances on the bridge with their own lifetime.
    ui::AgentHandle mount_agent_node(NodeId node, ui::AgentMount mount);
    bool unmount_agent_node(NodeId node);

    // Supported transition properties are Opacity, ScrollX, and ScrollY.
    // Starting a transition takes the current retained value as its origin.
    void animate(NodeId node, PropertyId property, float target);
    [[nodiscard]] size_t step_animations(uint32_t steps = 1);
    [[nodiscard]] std::vector<Win32Transition> transitions() const;
    void clear_animations() noexcept;

    [[nodiscard]] const Win32FrameStats& last_frame() const noexcept;
    [[nodiscard]] uint64_t total_frames() const noexcept;
    [[nodiscard]] uint64_t total_operations() const noexcept;

    // The native methods are safe no-ops on non-Windows hosts so contract
    // tests exercise the same class without a display server.
    [[nodiscard]] static constexpr bool native_backend_available() noexcept {
#ifdef _WIN32
        return true;
#else
        return false;
#endif
    }
    [[nodiscard]] bool create_window();
    void close_window() noexcept;
    [[nodiscard]] bool window_created() const noexcept;
    [[nodiscard]] void* native_window_handle() const noexcept;
    [[nodiscard]] bool show_window(int command = 5) noexcept; // SW_SHOW
    [[nodiscard]] int pump_messages(bool block);
    [[nodiscard]] bool dwm_backdrop_applied() const noexcept;
    void invalidate();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kova::ui_host
