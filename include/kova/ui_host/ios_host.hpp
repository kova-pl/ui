#pragma once
#include "kova/ui_host/apple_common.hpp"
#ifdef __APPLE__
#include <IOSurface/IOSurfaceRef.h>
#else
typedef struct __IOSurface* IOSurfaceRef;
#endif
#include <concepts>
#include <memory>
#include <stdexcept>
#ifdef __OBJC__
@class CALayer, UINavigationBar, UINavigationController, UISheetPresentationController, UITabBar, UIView, UIViewController;
#else
class CALayer; class UINavigationBar; class UINavigationController;
class UISheetPresentationController; class UITabBar; class UIView; class UIViewController;
#endif
namespace kova::ui_host { enum class IosInputKind { SingleLine, Multiline };
enum class IosHaptic { Light, Medium, Heavy, Success, Warning, Error, Selection }; struct IosHostOptions {
    std::string title = "Kova"; bool shows_navigation_bar = true; std::function<IosInputKind(ui::NodeId)> input_kind; };
struct IosSheetOptions { bool medium_detent = true, shows_grabber = true; }; class IosNativeHost { public:
    explicit IosNativeHost(IosHostOptions options = {}); ~IosNativeHost(); IosNativeHost(const IosNativeHost&) = delete;
    IosNativeHost& operator=(const IosNativeHost&) = delete; void apply(ui::MountBatch batch); void attach_to_controller(UIViewController* parent);
    [[nodiscard]] UIView* native_view() const; [[nodiscard]] UIView* native_view_of(ui::NodeId id) const;
    [[nodiscard]] CALayer* native_layer_of(ui::NodeId id = ui::kNoNode) const; [[nodiscard]] UINavigationController* navigation_controller() const;
    [[nodiscard]] UINavigationBar* navigation_bar() const; [[nodiscard]] UITabBar* tab_bar();
    template<class T> requires (std::same_as<T, UIView> || std::same_as<T, UINavigationController> || std::same_as<T, CALayer>)
    [[nodiscard]] T* hatch(ui::NodeId id = ui::kNoNode) const {
        if constexpr (std::same_as<T, UIView>) { return id == ui::kNoNode ? native_view() : native_view_of(id); }
        else if constexpr (std::same_as<T, CALayer>) { return native_layer_of(id); }
        else { if (id != ui::kNoNode) { throw std::invalid_argument("navigation Hatch requires the host root"); } return navigation_controller(); } }
    bool present_sheet(UIViewController* content, IosSheetOptions options = {}, bool animated = true); void dismiss_sheet(bool animated = true);
    [[nodiscard]] UISheetPresentationController* native_sheet() const; void haptic(IosHaptic feedback) const; void set_human_editing(bool editing);
    [[nodiscard]] bool human_editing() const; [[nodiscard]] bool is_human_editing() const; [[nodiscard]] bool has_marked_text() const;
    [[nodiscard]] std::optional<ui::NodeId> focused_editing_node() const; void end_human_editing(); void flush_deferred_text();
    [[nodiscard]] size_t deferred_text_updates() const; bool present_confirmation(std::string prompt, std::function<void(bool)> resolution = {});
    void resolve_confirmation(bool approved); void dismiss_confirmation(); [[nodiscard]] bool confirmation_visible() const;
    [[nodiscard]] std::string confirmation_prompt() const; [[nodiscard]] bool agent_actions_available() const;
    bool set_image(ui::NodeId id, std::span<const std::byte> encoded);
    void set_gpu_surface(ui::NodeId id, IOSurfaceRef surface, double contents_scale = 1); void set_spring(ui::NodeId id, float angular_frequency);
    bool step_animations(double dt_sec); [[nodiscard]] size_t node_count() const; [[nodiscard]] ui::Rect bounds_of(ui::NodeId id) const;
    [[nodiscard]] std::string text_of(ui::NodeId id) const; [[nodiscard]] ui::NodeId hit_test(ui::Viewport viewport, float x, float y) const;
    [[nodiscard]] std::string accessibility_tree_json() const; [[nodiscard]] std::string agent_snapshot() const;
    [[nodiscard]] std::string agent_query(std::string_view request) const; [[nodiscard]] std::string agent_act(std::string_view request);
    [[nodiscard]] static ui::ShapedText measure_text(std::string_view text, uint32_t font_token, float font_size, float width); private:
    struct State; std::shared_ptr<State> state_; };
} // namespace kova::ui_host
