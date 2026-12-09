#pragma once

#include "kova/ui_host/apple_common.hpp"

#include <IOSurface/IOSurfaceRef.h>

#include <concepts>
#include <memory>
#include <stdexcept>

#ifdef __OBJC__
@class CALayer, UINavigationBar, UINavigationController, UISheetPresentationController;
@class UITabBar, UIView, UIViewController;
#else
class CALayer;
class UINavigationBar;
class UINavigationController;
class UISheetPresentationController;
class UITabBar;
class UIView;
class UIViewController;
#endif

namespace kova::ui_host {

enum class IosInputKind { SingleLine, Multiline };
enum class IosHaptic { Light, Medium, Heavy, Success, Warning, Error, Selection };

struct IosHostOptions {
    std::string title = "Kova";
    bool shows_navigation_bar = true;
    // MountBatch v1 uses one Input primitive. Choose its UIKit control at creation.
    std::function<IosInputKind(ui::NodeId)> input_kind;
};

struct IosSheetOptions {
    bool medium_detent = true;
    bool shows_grabber = true;
};

// Use and destroy on the main thread. Embed the navigation_controller as the
// window root or attach it using UIKit view-controller containment.
class IosNativeHost {
public:
    explicit IosNativeHost(IosHostOptions options = {});
    ~IosNativeHost();
    IosNativeHost(const IosNativeHost&) = delete;
    IosNativeHost& operator=(const IosNativeHost&) = delete;

    void apply(ui::MountBatch batch);
    void attach_to_controller(UIViewController* parent);
    [[nodiscard]] UIView* native_view() const;
    [[nodiscard]] UIView* native_view_of(ui::NodeId id) const;
    [[nodiscard]] CALayer* native_layer_of(ui::NodeId id = ui::kNoNode) const;
    [[nodiscard]] UINavigationController* navigation_controller() const;
    [[nodiscard]] UINavigationBar* navigation_bar() const;
    // Creates the bottom bar on first use. Configure its items and delegate via UIKit.
    [[nodiscard]] UITabBar* tab_bar();

    // Borrowed UIKit objects. The navigation controller belongs to the host root.
    template<class T>
        requires (std::same_as<T, UIView> || std::same_as<T, UINavigationController> ||
                  std::same_as<T, CALayer>)
    [[nodiscard]] T* hatch(ui::NodeId id = ui::kNoNode) const {
        if constexpr (std::same_as<T, UIView>) {
            return id == ui::kNoNode ? native_view() : native_view_of(id);
        } else if constexpr (std::same_as<T, CALayer>) {
            return native_layer_of(id);
        } else {
            if (id != ui::kNoNode) throw std::invalid_argument("navigation Hatch requires the host root");
            return navigation_controller();
        }
    }

    // Present caller-owned content as a native sheet using the active host screen.
    bool present_sheet(UIViewController* content, IosSheetOptions options = {}, bool animated = true);
    void dismiss_sheet(bool animated = true);
    [[nodiscard]] UISheetPresentationController* native_sheet() const;
    void haptic(IosHaptic feedback) const;

    void set_human_editing(bool editing);
    [[nodiscard]] bool human_editing() const;
    [[nodiscard]] bool is_human_editing() const;
    [[nodiscard]] bool has_marked_text() const;
    [[nodiscard]] std::optional<ui::NodeId> focused_editing_node() const;
    void end_human_editing();
    void flush_deferred_text();
    [[nodiscard]] size_t deferred_text_updates() const;

    // The completion runs once. Returns false if the active screen cannot present.
    bool present_confirmation(std::string prompt, std::function<void(bool)> resolution = {});
    void resolve_confirmation(bool approved);
    void dismiss_confirmation();
    [[nodiscard]] bool confirmation_visible() const;
    [[nodiscard]] std::string confirmation_prompt() const;
    [[nodiscard]] bool agent_actions_available() const;

    // Image nodes accept encoded image data. A failed decode preserves the prior image.
    bool set_image(ui::NodeId id, std::span<const std::byte> encoded);
    // Canvas nodes also serve as GpuView surfaces. The layer retains the surface.
    // Synchronize rendering before handing it off. Pass null to clear the layer.
    void set_gpu_surface(ui::NodeId id, IOSurfaceRef surface, double contents_scale = 1);
    // Frequency zero disables the spring and snaps to the current target.
    void set_spring(ui::NodeId id, float angular_frequency);
    bool step_animations(double dt_sec);

    [[nodiscard]] size_t node_count() const;
    [[nodiscard]] ui::Rect bounds_of(ui::NodeId id) const;
    [[nodiscard]] std::string text_of(ui::NodeId id) const;
    [[nodiscard]] std::string accessibility_tree_json() const;
    [[nodiscard]] static ui::ShapedText measure_text(std::string_view text, uint32_t font_token,
                                                     float font_size, float width);

private:
    struct State;
    std::shared_ptr<State> state_;
};

struct IosAgentHandle {
    uint32_t idx = 0;
    uint64_t generation = 0;
    bool operator==(const IosAgentHandle&) const = default;
};

enum class IosAgentDecision : uint8_t { Deny, Allow, Cancel };

// Mirrors the policy-filtered semantic state consumed by the web adapter. Raw
// Secret/Redact values may live here; snapshots, queries and receipts mask them.
struct IosAgentState {
    std::optional<view_backend::Literal> value;
    std::optional<bool> is_set;
    std::optional<bool> is_open;
    std::optional<std::string> error;
    uint64_t version = 0;
};

struct IosAgentInvocation {
    IosAgentHandle target{};
    size_t index = 0;
    std::string_view action;
    std::span<const view_backend::Literal> args;
    uint64_t turn_id = 0;
    bool reveal = false;
};

struct IosAgentDispatch {
    bool committed = false;
    std::optional<std::string> error;
};

// The trusted renderer installs one mount per live logical control, including
// controls behind closed disclosures. Descriptors are already authenticated
// against the view/sidecar pair; policy_kind may be absent only for unknown
// origin defaults, which are treated as Allow unless origin is Sensitive.
struct IosAgentMount {
    view_backend::AgentNodeDescriptor descriptor;
    std::optional<view_backend::AgentPolicy> output_mask;
    std::optional<IosAgentHandle> parent;
    std::string key;
    std::function<std::string()> row_text;
    std::function<IosAgentState()> read;
    std::function<IosAgentDispatch(const IosAgentInvocation&)> dispatch;
    // Opens a closed disclosure through the agent focus channel. Success
    // returns a closure that restores the temporary disclosure.
    std::function<std::function<void()>(const IosAgentInvocation&)> disclose;
};

struct IosAgentOptions {
    // Called after generation/policy checks and before dispatch. Returning
    // Allow consumes the approval once; Deny/Cancel map to approval_denied or
    // cancelled. When unset, the bridge presents the host's UIKit
    // prompt and denies the step without executing it.
    std::function<IosAgentDecision(std::string_view prompt,
                                     const IosAgentInvocation&)> confirm;
    bool present_native_prompt = true;
    // Pure check of existing authorization for a guarded, read-only assertion.
    // The bridge never presents approval UI from the assertion path.
    std::function<bool(const IosAgentInvocation&)> authorize_expect;
};

class IosAgentBridge {
public:
    explicit IosAgentBridge(IosNativeHost* host = nullptr,
                              IosAgentOptions options = {});
    ~IosAgentBridge();

    IosAgentBridge(const IosAgentBridge&) = delete;
    IosAgentBridge& operator=(const IosAgentBridge&) = delete;

    IosAgentHandle mount(IosAgentMount mount);
    bool unmount(IosAgentHandle handle);
    [[nodiscard]] bool is_live(IosAgentHandle handle) const noexcept;
    void set_host(IosNativeHost* host) noexcept;
    void set_options(IosAgentOptions options);

    // Wire-shaped JSON matching contracts/agent_bridge_protocol.md.
    [[nodiscard]] std::string snapshot();
    [[nodiscard]] std::string query(std::string_view request);
    [[nodiscard]] std::string act(std::string_view request);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kova::ui_host
