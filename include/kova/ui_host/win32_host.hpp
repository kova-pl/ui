#pragma once
#include "kova/pal/kova_scene_pal.h"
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
enum class WinBackdrop : uint32_t { Automatic = 0, None = 1, Mica = 2, Acrylic = 3, MicaAlt = 4 };
[[nodiscard]] constexpr int32_t dwm_system_backdrop_type(WinBackdrop b) noexcept { return static_cast<int32_t>(b); }
[[nodiscard]] constexpr std::string_view win_backdrop_name(WinBackdrop b) noexcept {
    switch (b) {
    case WinBackdrop::Automatic: return "Automatic";
    case WinBackdrop::None: return "None";
    case WinBackdrop::Mica: return "Mica";
    case WinBackdrop::Acrylic: return "Acrylic";
    case WinBackdrop::MicaAlt: return "MicaAlt";
    }
    return "Unknown";
}
enum class Win32Surface : uint8_t { View, Text, Image, Scroll, VirtualList, Input, Canvas, Overlay };
[[nodiscard]] Win32Surface win32_surface(PrimitiveKind primitive) noexcept;
[[nodiscard]] std::string_view win32_surface_name(Win32Surface surface) noexcept;
struct Win32UiaRole {
    int32_t control_type_id = 50033;
    std::string_view control_type = "Pane";
    uint8_t heading_level = 0;
    bool operator==(const Win32UiaRole&) const = default;
};
[[nodiscard]] std::string_view win32_role_name(Role role) noexcept;
[[nodiscard]] Win32UiaRole win32_uia_role(Role role) noexcept;
[[nodiscard]] std::u16string utf8_to_utf16(std::string_view utf8);
struct Win32TextSpanSegment {
    uint32_t utf16_begin = 0, utf16_end = 0, color = 0, bg = 0, flags = 0;
    bool operator==(const Win32TextSpanSegment&) const = default;
};
[[nodiscard]] std::vector<Win32TextSpanSegment> resolve_win32_text_spans(
    std::string_view utf8, std::span<const ui::TextSpanRun> spans, uint32_t default_color);
struct Win32Spring {
    float value = 0, velocity = 0, target = 0, stiffness = 220, damping = 26;
    void set_target(float next) noexcept { target = next; }
    [[nodiscard]] bool settled(float eps = 1e-4f) const noexcept {
        return std::abs(value - target) <= eps && std::abs(velocity) <= eps;
    }
};
[[nodiscard]] bool step_win32_spring(Win32Spring& spring, float seconds = kWin32FrameSeconds) noexcept;
struct Win32Transition { NodeId node_id = kova::ui::kNoNode; PropertyId property = PropertyId::Opacity; Win32Spring spring; };
struct Win32ContractNode {
    NodeId id = kova::ui::kNoNode, parent = kova::ui::kNoNode;
    std::vector<NodeId> children, paint_children;
    uint32_t paint_order = 0, structural_slot_id = 0;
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
    float text_origin_x = 0, text_origin_y = 0, legacy_text_width = -1;
    ui::FontVariantNumeric font_variant_numeric = ui::FontVariantNumeric::Normal;
    bool legacy_text = true;
    uint32_t font_token = 0;
    float font_size = 14, border_width = 0;
    Rect bounds{}, world_bounds{}, physical_bounds{};
    KovaMountComposite composite{1, 0, 0, 1, 0, 0, 1, 0, 0};
    KovaMountPaint paint{};
    uint32_t visual_id = 0;
};
struct Win32CompositionVisual {
    uint32_t id = 0; NodeId node_id = kova::ui::kNoNode; uint32_t parent_visual_id = 0;
    Rect local_bounds{}, device_bounds{}; float opacity = 1;
};
enum class Win32LayerKind { Direct2D, GpuView, WebView2, OpacityGroup };
struct Win32SurfaceBinding { NodeId node_id; Win32LayerKind kind; };
struct Win32Layer {
    Win32LayerKind kind = Win32LayerKind::Direct2D;
    NodeId node_id = kova::ui::kNoNode, parent_group = kova::ui::kNoNode;
    std::vector<NodeId> paint_nodes, overlay_nodes;
    std::array<float, 6> transform{1, 0, 0, 1, 0, 0};
    std::optional<Rect> scroll_clip;
    Rect local_clip{};
    float radius = 0, opacity = 1;
    ui::GpuViewport viewport;
};
[[nodiscard]] std::vector<Win32Layer> plan_win32_layers(
    std::span<const Win32ContractNode> nodes, std::span<const Win32SurfaceBinding> surfaces, float scale);
#ifdef _WIN32
[[nodiscard]] std::shared_ptr<const ui::GpuSurface> win32_gpu_surface(IDXGISwapChain1* swap_chain);
#endif
using Win32WebView2Binding = std::function<bool(IDCompositionVisual* visual, ui::GpuViewport viewport)>;
struct Win32FrameStats {
    uint32_t operations = 0;
    std::array<uint32_t, 4> dirty_tier_ops{};
    uint32_t text_updates = 0, visuals_added = 0, visuals_removed = 0;
    bool backdrop_changed = false;
    [[nodiscard]] uint32_t dirty_ops(DirtyTier t) const noexcept { return dirty_tier_ops[static_cast<size_t>(t)]; }
};
enum class Win32WindowMode { Interactive, Accessory };
struct Win32WindowPolicy {
    uint32_t extended_style;
    int mouse_activate_result;
    [[nodiscard]] constexpr int show_command(int req) const noexcept { return extended_style != 0 && req != 0 ? 4 : req; }
};
[[nodiscard]] constexpr Win32WindowPolicy win32_window_policy(Win32WindowMode m) noexcept {
    return m == Win32WindowMode::Accessory ? Win32WindowPolicy{0x08000080, 3} : Win32WindowPolicy{0, 0};
}
struct Win32HostOptions {
    std::string title = "Kova";
    uint32_t width = 1280, height = 800, dpi = kWin32BaseDpi;
    WinBackdrop backdrop = WinBackdrop::None;
    bool dark_mode = true;
    Win32WindowMode window_mode = Win32WindowMode::Interactive;
};
struct Win32TextEditState {
    bool focused = false, composing = false;
    uint32_t selection_start = 0, selection_end = 0;
    bool operator==(const Win32TextEditState&) const = default;
};
class Win32NativeHost {
public:
    explicit Win32NativeHost(Win32HostOptions options = {});
    ~Win32NativeHost();
    Win32NativeHost(const Win32NativeHost&) = delete;
    Win32NativeHost& operator=(const Win32NativeHost&) = delete;
    Win32NativeHost(Win32NativeHost&&) noexcept;
    Win32NativeHost& operator=(Win32NativeHost&&) noexcept;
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
    [[nodiscard]] std::vector<Win32ContractNode> nodes() const;
    [[nodiscard]] std::span<const Win32CompositionVisual> visuals() const noexcept;
    [[nodiscard]] NodeId hit_test(float x, float y) const;
    [[nodiscard]] std::string accessibility_tree_json() const;
    [[nodiscard]] std::string agent_snapshot() const;
    [[nodiscard]] std::string agent_query(std::string_view request) const;
    [[nodiscard]] std::string agent_act(std::string_view request);
    void set_gpu_view(NodeId node, std::shared_ptr<ui::GpuViewHost> view);
    void set_webview2_visual(NodeId node, Win32WebView2Binding binding);
    [[nodiscard]] std::vector<Win32Layer> composition_layers() const;
    [[nodiscard]] ui::Hatch<ui::Win32View> hatch(NodeId node = kova::ui::kNoNode);
    void set_text_edit_state(NodeId node, Win32TextEditState state);
    [[nodiscard]] Win32TextEditState text_edit_state(NodeId node) const;
    [[nodiscard]] bool human_editing(NodeId node) const;
    [[nodiscard]] bool bind_native_editor(NodeId node, void* editor, void* tsf_context = nullptr);
    bool bind_text_input(NodeId node, std::shared_ptr<const ui::TextInputClient> client);
    bool focus_text_input(NodeId node);
    [[nodiscard]] bool text_input_composing(NodeId node) const;
#ifdef _WIN32
    [[nodiscard]] ITfContextOwner* text_input_context_owner(NodeId node) const noexcept;
#endif
    void animate(NodeId node, PropertyId property, float target);
    [[nodiscard]] size_t step_animations(uint32_t steps = 1);
    [[nodiscard]] std::vector<Win32Transition> transitions() const;
    void clear_animations() noexcept;
    [[nodiscard]] const Win32FrameStats& last_frame() const noexcept;
    [[nodiscard]] uint64_t total_frames() const noexcept;
    [[nodiscard]] uint64_t total_operations() const noexcept;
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
    [[nodiscard]] bool show_window(int command = 5) noexcept;
    [[nodiscard]] int pump_messages(bool block);
    [[nodiscard]] bool dwm_backdrop_applied() const noexcept;
    void invalidate();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace kova::ui_host
