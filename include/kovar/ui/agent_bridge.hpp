#pragma once

#include "kovar/ui/command_registry.hpp"
#include "kovar/ui/mount_batch.hpp"
#include "kovar/view_backend/agent_schema.hpp"

#include <chrono>
#include <functional>
#include <stop_token>
#include <memory>

namespace kovar::ui {

struct AgentHandle {
    uint32_t idx;
    uint64_t generation;
    bool operator==(const AgentHandle&) const = default;
};

using AgentAddress = std::variant<std::string, AgentHandle>;

enum class ChangeSource { Mouse, Touch, Pen, Keyboard, Shortcut, Virtual, Programmatic, Agent, Human };

enum class ChangeReason {
    TriggerPress, TriggerHover, TriggerFocus, ItemPress, Press, ClosePress, ClearPress,
    RemovePress, ListNavigation, InputChange, OutsidePress, EscapeKey, FocusOut, WindowBlur,
    ParentClose, SubmenuSwitch, Swipe, Back, Shortcut, CommandPalette, FindInPage, ItemRemoved,
    Reset, Restore, ActionResolved, Timeout, Unmount, Imperative,
};

struct ChangeMeta {
    ChangeSource source = ChangeSource::Programmatic;
    ChangeReason reason = ChangeReason::Imperative;
    bool committed = true;
    uint64_t turn_id = 0;
};

struct AgentInvocation {
    AgentHandle target;
    size_t index;
    std::string_view action;
    std::span<const view_backend::Literal> args;
    ChangeMeta change;
    uint64_t expected_version;
    bool reveal = false;
    std::optional<uint32_t> callback_import;
};

struct AgentDispatch {
    bool committed = false;
    std::optional<std::string> error;
    std::optional<AgentHandle> restored;
    // A deferred controller returns its commit waiter from dispatch. The
    // bridge calls it on the agent turn thread after leaving controller entry.
    std::function<AgentDispatch()> await_commit;
};

enum class AgentDecision { Deny, Allow, Cancel };
enum class UndoSource { Agent };

struct GhostPreviewOverlay {
    AgentHandle target;
    std::optional<NodeId> anchor_node;
    std::optional<Rect> anchor_rect;
    std::string target_label;
    std::string action_label;
    std::string prompt;
    std::optional<view_backend::Literal> previous_value;
    std::optional<view_backend::Literal> proposed_value;
    bool clears_value = false;
    bool redacted = false;
    bool non_focus_stealing = true;
    std::stop_token cancel;
};

struct AgentHost {
    // Trusted human decision for this exact invocation. The renderer anchors
    // the ghost banner without moving human focus and keeps it out of the mount
    // registry. Prompt UI should honor the stop token and monotonic deadline.
    using Time = std::chrono::steady_clock::time_point;
    std::function<AgentDecision(const AgentInvocation&, std::string_view prompt, Time deadline,
                                std::stop_token)> allow;
    std::function<Time()> monotonic_now = std::chrono::steady_clock::now;
    std::chrono::milliseconds max_approval_age = std::chrono::minutes(5);
    bool require_approval = false;
    // Pure check of existing authorization for a guarded, read-only assertion.
    std::function<bool(const AgentInvocation&)> authorize_expect;
    // A host-owned temporary guard, checked after approval, before validation,
    // and again on the controller executor before dispatch.
    std::function<bool(const AgentInvocation&)> allow_dispatch;
    // Trusted overlay layer, outside the semantic mount registry. Called for
    // publication and removal. Render without changing the human focus channel.
    std::function<void(const std::optional<GhostPreviewOverlay>&)> ghost_preview_changed;
    // Run the final guard check and controller entry on the controller or UI
    // thread and return when entry returns. Run inline if omitted.
    std::function<void(const std::function<void()>&)> dispatch_to_ui;
    // Trusted in-process inspection of the rendered accessibility tree.
    std::function<std::string()> inspect_accessibility;
};

struct AgentState {
    std::optional<view_backend::Literal> value;
    std::optional<bool> is_set;
    std::optional<bool> is_open;
    std::optional<std::string> error;
    std::optional<std::string> button_text;
    bool shown = true;
    bool popup = false;
    bool repeats_trigger = false;
    // Advance this on committed state changes, including changes with no public value.
    uint64_t version = 0;
};

struct AgentVirtualRow {
    uint32_t template_id;
    uint32_t structural_slot_id;
    std::string label;
    std::optional<AgentHandle> mounted;
};

struct AgentVirtualPage {
    std::vector<AgentVirtualRow> rows;
    std::optional<size_t> from;
};

// Indexed, read-only data independent of mounted rows and viewport state.
// Hosts can also bind a backend that provides its own cursors via virtual_page.
struct VirtualDataSource {
    static constexpr size_t page_size = 50;
    std::function<size_t()> row_count;
    std::function<AgentVirtualRow(size_t)> row_at;

    [[nodiscard]] AgentVirtualPage page(size_t from, size_t limit = page_size) const;
};

struct AgentCommandBinding {
    std::string action;
    CommandSpec command;
};

// Installed by the trusted renderer in view order, including logical instances
// behind closed disclosures. The key is stable across remounts and must be
// unique within this descriptor and parent. It is never used as a live ref.
struct AgentMount {
    uint32_t template_id;
    uint32_t structural_slot_id;
    std::optional<AgentHandle> parent;
    std::string key;
    std::function<AgentState()> read;
    std::optional<bool> default_boolean;
    // A pure source read with a maximum row count, independent of the viewport.
    std::function<AgentVirtualPage(size_t from, size_t limit)> virtual_page;
    std::optional<view_backend::CodecId> value_codec;
    // Pure validation, followed by synchronous entry into the checked
    // controller. Return an await_commit callback if the commit is deferred.
    // The host enforces expected_version at commit time for controllers
    // independently writable outside this bridge.
    std::function<std::optional<std::string>(const AgentInvocation&)> validate;
    std::function<AgentDispatch(const AgentInvocation&, std::stop_token)> dispatch;
    // Open using the agent focus channel, preserving the human panel. Success
    // returns an undo closure which restores temporary disclosure without
    // overwriting subsequent human changes.
    std::function<std::function<void()>(const AgentInvocation&)> disclose;
    // Semantic field name, independent of the stable key of a repeated node.
    std::string history_key = "value";
    std::optional<NodeId> preview_node;
    std::function<std::optional<Rect>()> preview_rect;
    // Attach shortcuts and palette actions to declared semantic actions.
    std::vector<AgentCommandBinding> commands;
    std::optional<VirtualDataSource> virtual_source;
    // Simulator text actions identify the edited node independently of the preview anchor.
    NodeId text_target = kNoNode;
};

struct AgentQuery {
    std::string text;
    std::string kind;
    std::optional<AgentAddress> within;
    size_t from = 0;
    bool closed = false;
    bool probe_closed = false;
};

struct AgentToolHints {
    bool untrustedContentHint = true;
    bool readOnlyHint = false;
    bool consequentialHint = false;
};

class AgentBridge {
public:
    static constexpr AgentToolHints snapshot_hints{.readOnlyHint = true};
    static constexpr AgentToolHints query_hints{};
    static constexpr AgentToolHints act_hints{.consequentialHint = true};

    AgentBridge(std::string_view trusted_view_hir, std::string_view sidecar, AgentHost host = {},
                uint64_t generation_base = 1);
    AgentBridge(std::span<const uint8_t> trusted_kview,
                const view_backend::ViewHostRegistry& registry,
                bool sandbox_mode, std::string_view sidecar, AgentHost host = {},
                uint64_t generation_base = 1);
    ~AgentBridge();

    AgentBridge(const AgentBridge&) = delete;
    AgentBridge& operator=(const AgentBridge&) = delete;

    AgentHandle mount(AgentMount mount);
    bool unmount(AgentHandle handle);
    // Unmounting an ancestor retires its descendants as well.
    [[nodiscard]] bool is_live(AgentHandle handle) const;
    // The first generation the next mount will allocate. Hosts carrying the
    // allocation across bridge lifetimes use this as the next base.
    [[nodiscard]] uint64_t next_generation() const;
    [[nodiscard]] std::optional<GhostPreviewOverlay> ghost_preview() const;
    bool cancel_ghost_preview();
    [[nodiscard]] CommandRegistry& command_registry() noexcept;
    [[nodiscard]] std::string commands(std::string_view text = {});

    // Call from committed host controller callbacks, including human input.
    // A removal is recorded before unmount and names its owning collection.
    void record_change(AgentHandle handle, std::optional<view_backend::Literal> previous,
                       std::optional<view_backend::Literal> value, ChangeMeta change);
    void record_removal(AgentHandle item, AgentHandle collection, ChangeMeta change);

    [[nodiscard]] std::string accessibility_tree_json() const;
    [[nodiscard]] std::string snapshot();
    [[nodiscard]] std::string query(const AgentQuery& request, std::stop_token cancel = {});
    [[nodiscard]] std::string query(std::string_view request, std::stop_token cancel = {});
    [[nodiscard]] std::string act(std::string_view request, std::stop_token cancel = {});
    [[nodiscard]] std::string observe(uint64_t after_id = 0);
    [[nodiscard]] std::string history();
    [[nodiscard]] std::string undo_source(UndoSource source, std::stop_token cancel = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kovar::ui
