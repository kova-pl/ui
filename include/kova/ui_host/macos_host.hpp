#pragma once
#include "kova/pal/kova_scene_pal.h"
#ifdef __APPLE__
#include <IOSurface/IOSurfaceRef.h>
#endif
#ifdef __OBJC__
@class NSView;
#endif
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
namespace kova::ui_host {
#ifdef __APPLE__
[[nodiscard]] std::shared_ptr<const ui::GpuSurface> macos_gpu_surface(IOSurfaceRef surface);
#endif
#ifdef __OBJC__
[[nodiscard]] NSView* appkit_view(ui::HatchView<ui::AppKitView> view) noexcept;
#endif
enum class MacOsActivationPolicy : uint8_t { Regular = 0, Accessory = 1, Prohibited = 2 }; struct MacOsHostOptions {
    std::string title = "Kova"; uint32_t width = 960, height = 640; bool non_activating_panel = true;
    MacOsActivationPolicy activation_policy = MacOsActivationPolicy::Accessory; }; class MacOsNativeHost { public:
    struct Spring { float angular_frequency = 24; }; explicit MacOsNativeHost(MacOsHostOptions options = {}); ~MacOsNativeHost();
    MacOsNativeHost(const MacOsNativeHost&) = delete; MacOsNativeHost& operator=(const MacOsNativeHost&) = delete;
    [[nodiscard]] const MacOsHostOptions& options() const noexcept; void apply(ui::MountBatch batch); void attach_to_view(void* parent_view);
    bool bind_text_input(ui::NodeId id, std::shared_ptr<const ui::TextInputClient> client); bool focus_text_input(ui::NodeId id);
    bool show_text_definition(ui::NodeId id, ui::Utf16Range range); void set_human_editing(bool editing) noexcept;
    [[nodiscard]] bool human_editing() const noexcept; [[nodiscard]] bool is_human_editing() const; [[nodiscard]] bool has_marked_text() const;
    [[nodiscard]] std::optional<ui::NodeId> focused_editing_node() const; void end_human_editing(); void flush_deferred_text();
    [[nodiscard]] size_t deferred_text_updates() const noexcept; void* create_panel(); void destroy_panel(); [[nodiscard]] void* native_panel() const;
    [[nodiscard]] bool panel_created() const noexcept; [[nodiscard]] bool panel_non_activating() const;
    [[nodiscard]] bool panel_can_become_key_window() const; void show_panel(); void hide_panel(); [[nodiscard]] bool panel_visible() const;
    void present_confirmation(std::string prompt, std::function<void(bool)> resolution = {}); void resolve_confirmation(bool approved);
    void dismiss_confirmation(); [[nodiscard]] bool confirmation_visible() const; [[nodiscard]] std::string confirmation_prompt() const;
    [[nodiscard]] void* native_confirmation_panel() const; [[nodiscard]] bool confirmation_can_become_key_window() const;
    void set_spring(ui::NodeId id, std::optional<Spring> spring); bool step_animations(double dt_sec);
    void set_gpu_view(ui::NodeId id, std::shared_ptr<ui::GpuViewHost> view); size_t present_gpu_frames();
    [[nodiscard]] ui::Hatch<ui::AppKitView> hatch(ui::NodeId id = ui::kNoNode); [[nodiscard]] void* native_view() const;
    [[nodiscard]] void* native_view_of(ui::NodeId id) const; [[nodiscard]] size_t node_count() const;
    [[nodiscard]] ui::Rect bounds_of(ui::NodeId id) const; [[nodiscard]] std::string text_of(ui::NodeId id) const;
    [[nodiscard]] bool layer_backed(ui::NodeId id) const; [[nodiscard]] std::string accessibility_role_of(ui::NodeId id) const;
    [[nodiscard]] bool has_visual_effect_backdrop(ui::NodeId id) const;
    [[nodiscard]] ui::NodeId hit_test(ui::Viewport viewport, float x, float y) const; [[nodiscard]] std::string accessibility_tree_json() const;
    [[nodiscard]] std::string agent_snapshot() const; [[nodiscard]] std::string agent_query(std::string_view request) const;
    [[nodiscard]] std::string agent_act(std::string_view request);
    [[nodiscard]] static ui::ShapedText measure_text(std::string_view text, uint32_t font_token, float font_size, float width); private:
    struct State; std::unique_ptr<State> state_; };
} // namespace kova::ui_host
