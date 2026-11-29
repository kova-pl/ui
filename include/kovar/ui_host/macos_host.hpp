#pragma once

#include "kovar/ui/layout_pipeline.hpp"
#include "kovar/ui/gpu_view.hpp"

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
#include <vector>

namespace kovar::ui { struct TextInputClient; struct Utf16Range; }

namespace kovar::ui_host {

#ifdef __APPLE__
// Retains the ready-to-present IOSurface and holds its use count. A renderer
// reusing its own surfaces must also honor IOSurfaceIsInUse before writing.
[[nodiscard]] std::shared_ptr<const ui::GpuSurface> macos_gpu_surface(IOSurfaceRef surface);
#endif
#ifdef __OBJC__
[[nodiscard]] NSView* appkit_view(ui::HatchView<ui::AppKitView> view) noexcept;
#endif

enum class MacOsActivationPolicy : uint8_t {
    Regular = 0,
    Accessory = 1,
    Prohibited = 2,
};

struct MacOsHostOptions {
    std::string title = "Kovar";
    uint32_t width = 960;
    uint32_t height = 640;
    // Agent-facing panels must not activate the application or take key focus.
    bool non_activating_panel = true;
    MacOsActivationPolicy activation_policy = MacOsActivationPolicy::Accessory;
};

// Owns a flipped AppKit content view that can be embedded in a window. Use and
// destroy the host on the main thread. The constructor initializes AppKit.
class MacOsNativeHost {
public:
    struct Spring {
        // Critically damped, with angular frequency in radians per second.
        float angular_frequency = 24;
    };

    explicit MacOsNativeHost(MacOsHostOptions options = {});
    ~MacOsNativeHost();
    MacOsNativeHost(const MacOsNativeHost&) = delete;
    MacOsNativeHost& operator=(const MacOsNativeHost&) = delete;

    [[nodiscard]] const MacOsHostOptions& options() const noexcept;

    // Applies operations synchronously in wire order. Batch storage may be
    // reused as soon as this returns.
    //
    // SetText targeting the human-focused field editor is deferred instead of
    // replacing fieldValue, which would end IME composition and reset the
    // selection. All other updates leave the first responder and active field
    // editor untouched.
    void apply(ui::MountBatch batch);

    // Embed into the supplied NSView and fill its bounds. Pass nullptr to
    // detach. This preserves composites on trees mounted before embedding.
    void attach_to_view(void* parent_view);

    // Bind a mounted Canvas or View. The surface can become first responder
    // via normal AppKit focus or focus_text_input. Pass nullptr to detach.
    bool bind_text_input(ui::NodeId id, std::shared_ptr<const ui::TextInputClient> client);
    bool focus_text_input(ui::NodeId id);
    bool show_text_definition(ui::NodeId id, ui::Utf16Range range);

    // A human editing control is guarded even when it is not an input node yet
    // (for example, an application-owned NSTextView field editor).
    void set_human_editing(bool editing) noexcept;
    [[nodiscard]] bool human_editing() const noexcept;
    [[nodiscard]] bool is_human_editing() const;
    [[nodiscard]] bool has_marked_text() const;
    [[nodiscard]] std::optional<ui::NodeId> focused_editing_node() const;
    // Ends the explicit guard. Deferred text is applied once its control no
    // longer owns the active field editor.
    void end_human_editing();
    // Applies every deferred text update whose control is no longer editing.
    void flush_deferred_text();
    [[nodiscard]] size_t deferred_text_updates() const noexcept;

    // Creates the host in a titled NSPanel. The panel is non-activating by
    // default; show_panel() never calls activateIgnoringOtherApps or
    // makeKeyAndOrderFront. An embedded root stays with its current parent;
    // detach it first to transfer it into the panel. Returns a borrowed NSPanel
    // pointer.
    void* create_panel();
    void destroy_panel();
    [[nodiscard]] void* native_panel() const;
    [[nodiscard]] bool panel_created() const noexcept;
    [[nodiscard]] bool panel_non_activating() const;
    [[nodiscard]] bool panel_can_become_key_window() const;
    void show_panel();
    void hide_panel();
    [[nodiscard]] bool panel_visible() const;

    // A host-controlled confirmation prompt. The confirmation panel is never
    // part of the agent tree, never becomes key, and never receives the human
    // field editor. resolution is invoked once on approve/deny.
    void present_confirmation(std::string prompt,
                              std::function<void(bool)> resolution = {});
    void resolve_confirmation(bool approved);
    void dismiss_confirmation();
    [[nodiscard]] bool confirmation_visible() const;
    [[nodiscard]] std::string confirmation_prompt() const;
    [[nodiscard]] void* native_confirmation_panel() const;
    [[nodiscard]] bool confirmation_can_become_key_window() const;

    // Opt the node into spring transitions for subsequent transform/opacity
    // targets. Passing nullopt snaps to the current target. Scroll is immediate.
    void set_spring(ui::NodeId id, std::optional<Spring> spring);
    // Call on the main thread from a display link or during a headless test.
    // Returns true while any transitions still need ticks.
    bool step_animations(double dt_sec);

    // Mount behind the node's children. A null view detaches and stops its
    // renderer. A mounted GpuViewHost belongs to this presentation thread.
    void set_gpu_view(ui::NodeId id, std::shared_ptr<ui::GpuViewHost> view);
    // Called by the display link. Also usable when embedding without a window.
    size_t present_gpu_frames();

    [[nodiscard]] ui::Hatch<ui::AppKitView> hatch(ui::NodeId id = ui::kNoNode);

    // Borrowed NSView pointers.
    // Node-specific accessors throw std::out_of_range for unknown IDs.
    [[nodiscard]] void* native_view() const;
    [[nodiscard]] void* native_view_of(ui::NodeId id) const;
    [[nodiscard]] size_t node_count() const;
    [[nodiscard]] ui::Rect bounds_of(ui::NodeId id) const;
    [[nodiscard]] std::string text_of(ui::NodeId id) const;
    [[nodiscard]] bool layer_backed(ui::NodeId id) const;
    [[nodiscard]] std::string accessibility_role_of(ui::NodeId id) const;
    [[nodiscard]] bool has_visual_effect_backdrop(ui::NodeId id) const;
    [[nodiscard]] std::string accessibility_tree_json() const;

    // Pass as ui::TextMeasure to ShapedTextCache or the layout pipeline.
    // Uses CoreText and can run on the engine thread independently of the host.
    [[nodiscard]] static ui::ShapedText measure_text(std::string_view text, uint32_t font_token,
                                                     float font_size, float width);

private:
    struct State;
    std::unique_ptr<State> state_;
};

struct MacOsAgentHandle {
    uint32_t idx = 0;
    uint64_t generation = 0;
    bool operator==(const MacOsAgentHandle&) const = default;
};

enum class MacOsAgentDecision : uint8_t { Deny, Allow, Cancel };

// Mirrors the policy-filtered semantic state consumed by the web adapter. Raw
// Secret/Redact values may live here; snapshots, queries and receipts mask them.
struct MacOsAgentState {
    std::optional<view_backend::Literal> value;
    std::optional<bool> is_set;
    std::optional<bool> is_open;
    std::optional<std::string> error;
    uint64_t version = 0;
};

struct MacOsAgentInvocation {
    MacOsAgentHandle target{};
    size_t index = 0;
    std::string_view action;
    std::span<const view_backend::Literal> args;
    uint64_t turn_id = 0;
    bool reveal = false;
};

struct MacOsAgentDispatch {
    bool committed = false;
    std::optional<std::string> error;
};

// The trusted renderer installs one mount per live logical control, including
// controls behind closed disclosures. Descriptors are already authenticated
// against the view/sidecar pair; policy_kind may be absent only for unknown
// origin defaults, which are treated as Allow unless origin is Sensitive.
struct MacOsAgentMount {
    view_backend::AgentNodeDescriptor descriptor;
    std::optional<view_backend::AgentPolicy> output_mask;
    std::optional<MacOsAgentHandle> parent;
    std::string key;
    std::function<std::string()> row_text;
    std::function<MacOsAgentState()> read;
    std::function<MacOsAgentDispatch(const MacOsAgentInvocation&)> dispatch;
    // Opens a closed disclosure through the agent focus channel. Success
    // returns a closure that restores the temporary disclosure.
    std::function<std::function<void()>(const MacOsAgentInvocation&)> disclose;
};

struct MacOsAgentOptions {
    // Called after generation/policy checks and before dispatch. Returning
    // Allow consumes the approval once; Deny/Cancel map to approval_denied or
    // cancelled. When unset, the bridge presents the host's non-activating
    // prompt and denies the step without executing it.
    std::function<MacOsAgentDecision(std::string_view prompt,
                                     const MacOsAgentInvocation&)> confirm;
    bool present_non_activating_prompt = true;
    // Pure check of existing authorization for a guarded, read-only assertion.
    // The bridge never presents approval UI from the assertion path.
    std::function<bool(const MacOsAgentInvocation&)> authorize_expect;
};

class MacOsAgentBridge {
public:
    explicit MacOsAgentBridge(MacOsNativeHost* host = nullptr,
                              MacOsAgentOptions options = {});
    ~MacOsAgentBridge();

    MacOsAgentBridge(const MacOsAgentBridge&) = delete;
    MacOsAgentBridge& operator=(const MacOsAgentBridge&) = delete;

    MacOsAgentHandle mount(MacOsAgentMount mount);
    bool unmount(MacOsAgentHandle handle);
    [[nodiscard]] bool is_live(MacOsAgentHandle handle) const noexcept;
    void set_host(MacOsNativeHost* host) noexcept;
    void set_options(MacOsAgentOptions options);

    [[nodiscard]] std::string accessibility_tree_json() const;

    // Wire-shaped JSON matching contracts/agent_bridge_protocol.md.
    [[nodiscard]] std::string snapshot();
    [[nodiscard]] std::string query(std::string_view request);
    [[nodiscard]] std::string act(std::string_view request);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kovar::ui_host
