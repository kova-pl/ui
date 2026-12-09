#pragma once

#include "kova/ui/agent_bridge.hpp"
#include "kova/ui/layout_pipeline.hpp"

#include <functional>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace kova::ui_host {
class MacOsNativeHost;
class Win32NativeHost;
class Gtk4NativeHost;
}

namespace kova::ui {

using view_backend::Literal;
using view_backend::PropertyId;
using view_backend::ViewHirUnit;
using view_backend::ContextMenuEvent;
using view_backend::CursorStyle;
using view_backend::Key;
using view_backend::KeyEvent;
using view_backend::ModMask;
using view_backend::PhysicalKey;
using view_backend::PointerButton;
using view_backend::PointerEvent;
using view_backend::PointerKind;
using view_backend::WheelEvent;
using view_backend::WheelPhase;

class SimWindow;
using SignalId = uint32_t;

// Each MIME representation contains its original bytes. Representations of a
// single item are alternatives, and the item order is preserved.
using TransferBytes = std::vector<uint8_t>;
struct TransferItem {
    std::map<std::string, TransferBytes, std::less<>> formats;
    bool operator==(const TransferItem&) const = default;
};
using TransferData = std::vector<TransferItem>;

enum class DropPhase : uint8_t { Hover, Drop, Leave };
struct DropEvent {
    float x, y;
    DropPhase phase;
    // During Hover, values are empty and the MIME keys advertise the offer.
    TransferData items;
};

using TransferRead = std::function<void(std::optional<TransferData>)>;
struct Transfer {
    std::function<bool(const TransferData&)> write_clipboard;
    // Invokes the completion once on the UI thread. An empty optional signals
    // failure. A successful read may contain zero matching items.
    std::function<void(TransferRead)> read_clipboard;
};

inline constexpr std::string_view kTransferEnvelope = "application/x-kova-transfer-v1";
inline constexpr size_t kMaxTransferBytes = 64 * 1024 * 1024;
[[nodiscard]] bool transfer_mime_supported(std::string_view mime) noexcept;
[[nodiscard]] std::optional<TransferBytes> encode_transfer(const TransferData& data);
[[nodiscard]] std::optional<TransferData> decode_transfer(std::span<const uint8_t> bytes);

// The mounted surface owns the document, selection and rendering of preedit.
// All offsets are half-open UTF-16 code units. Geometry is in logical units
// from the top left of the host content area, after layout, scrolling and scale.
struct Utf16Range {
    uint32_t start = 0, end = 0;
    bool operator==(const Utf16Range&) const = default;
};

struct TextSelection {
    uint32_t anchor = 0, focus = 0;
    [[nodiscard]] Utf16Range range() const noexcept {
        return anchor <= focus ? Utf16Range{anchor, focus} : Utf16Range{focus, anchor};
    }
};

struct TextPoint { float x, y; };

// Callbacks run synchronously on the UI thread. An unspecified replacement
// targets the mark if present, otherwise the selection. The selection passed
// to set_marked_text is relative to the new preedit. Empty preedit restores the
// original text and selection. Unmark accepts the current preedit as text.
struct TextInputClient {
    std::function<void(std::optional<Utf16Range>, std::u16string_view)> replace_text;
    std::function<void(std::optional<Utf16Range>, std::u16string_view, Utf16Range)> set_marked_text;
    std::function<void()> unmark_text, insert_newline, delete_backward, delete_forward;
    std::function<TextSelection()> selection;
    std::function<std::optional<Utf16Range>()> marked_range;
    std::function<std::u16string(Utf16Range)> text_for_range;
    std::function<std::optional<Rect>(Utf16Range)> bounds_for_range;
    std::function<std::optional<uint32_t>(TextPoint)> character_index_at;
    // Read-only UTF-16 length of the current document, including preedit.
    // Required for simulator edits that supply an explicit replacement range.
    std::function<size_t()> document_length;

    [[nodiscard]] bool complete() const noexcept;
    [[nodiscard]] bool composing() const;
    [[nodiscard]] std::optional<Rect> caret_bounds() const;
    bool cancel_composition() const;
};

struct TextInputStep {
    enum class Kind { SetMarked, Replace, Unmark, Newline, DeleteBackward, DeleteForward, Escape };
    Kind kind;
    std::optional<Utf16Range> replacement;
    std::u16string_view text;
    Utf16Range selected_in_preedit;
};

struct FocusEvent {
    NodeId target;
    bool focused;
};

// TextInputStep borrows its text for the duration of the dispatch.
using InputEvent = std::variant<KeyEvent, PointerEvent, WheelEvent, ContextMenuEvent, DropEvent,
                                FocusEvent, TextInputStep>;
using InputHandler = std::function<bool(SimWindow&, NodeId, const InputEvent&)>;

enum class EventKind : uint8_t { Click, Input, Scroll };

struct SimEvent {
    EventKind kind;
    NodeId node_id;
    std::string_view text;
    float dx = 0, dy = 0;
};

using EventHandler = std::function<void(SimWindow&, const SimEvent&)>;

struct Accessibility {
    Role role = Role::None;
    std::string name;
    AccessibilityMetadata metadata;
    VirtualAccessibilityProvider virtual_accessibility;
};

struct HirLocation {
    uint64_t view_id;
    uint32_t template_id, structural_slot_id;
    std::span<const uint64_t> item_keys;
};

// Wave 1 HIR carries import identities, opaque event IDs and Each counts.
// These bindings supply host values, event routing, and stable item identities.
struct HirHostBindings {
    std::function<Literal(const view_backend::FieldImport&)> read_field;
    std::function<SignalId(const view_backend::FieldImport&)> resolve_signal;
    std::function<size_t(const view_backend::CallbackImport&)> thunk_arity;
    std::function<Literal(const view_backend::CallbackImport&, std::span<const Literal>)> call_thunk;
    std::function<void(SimWindow&, const view_backend::CallbackImport&, const SimEvent&)> dispatch_event;
    std::function<const ViewHirUnit*(const view_backend::ChildViewImport&)> resolve_child;
    std::function<std::vector<uint64_t>(HirLocation, uint32_t count)> item_keys;
    // Supply the provider closure for HIR slots declaring VirtualAccessibility.
    std::function<Accessibility(HirLocation)> accessibility;
    std::array<std::optional<uint32_t>, 3> event_ids{}; // Click, Input, Scroll
    std::function<bool(SimWindow&, const view_backend::CallbackImport&, NodeId,
                       const InputEvent&)> dispatch_input;
};

// UI-thread timer queue with explicit virtual time. Driver operations never
// sleep, and scheduled callbacks observe their virtual deadline.
class SimClock {
public:
    struct TimerHandle {
        uint64_t id = 0;
        bool operator==(const TimerHandle&) const = default;
    };

    using TimerCallback = std::function<void()>;
    using FilmSample = std::function<void(uint64_t)>;

    explicit SimClock(uint64_t start_ms = 0);
    ~SimClock();
    SimClock(const SimClock&) = delete;
    SimClock& operator=(const SimClock&) = delete;

    [[nodiscard]] uint64_t now_ms() const noexcept;
    [[nodiscard]] TimerHandle schedule(uint64_t delay_ms, TimerCallback callback);
    [[nodiscard]] bool cancel(TimerHandle handle);
    void advance(uint64_t delta_ms);
    [[nodiscard]] uint64_t settle(uint64_t max_budget_ms);
    [[nodiscard]] bool is_quiescent() const noexcept;
    // True when the last drive stopped at its callback cap with due work left.
    // The clock then remains at the last completed callback deadline.
    [[nodiscard]] bool callback_limit_reached() const noexcept;
    void film(uint64_t duration_ms, uint64_t step_ms, const FilmSample& sample);

private:
    struct State;
    std::unique_ptr<State> state_;
};

class SimWindow {
public:
    static constexpr double frame_budget_ms = 8.33;
    explicit SimWindow(Viewport viewport, TextMeasure measure = nullptr,
                       TextBackend backend = TextBackend::Deterministic,
                       Viewport quantum = {});
    explicit SimWindow(Viewport viewport, TextMeasure measure, Viewport quantum);
    ~SimWindow();
    SimWindow(const SimWindow&) = delete;
    SimWindow& operator=(const SimWindow&) = delete;

    // Mount into an empty window and commit once. The HIR is retained by value.
    void mount_view_hir(const ViewHirUnit& unit, HirHostBindings host = {});
    NodeId create_node(NodeId parent, NodeSpec spec, NodeId before = kNoNode);
    // Refresh the keys of a mounted Each whose count stayed the same.
    void refresh_hir_children(NodeId parent, uint32_t structural_slot_id);
    void remove_node(NodeId id);
    void reorder_children(NodeId parent, std::span<const NodeId> order);
    void set_style(NodeId id, Style style);
    void set_text(NodeId id, std::string_view text);
    void set_text_spans(NodeId id, std::span<const TextSpanRun> spans);
    void set_name(NodeId id, std::string_view name);
    void set_property(NodeId id, PropertyId property, const Literal& value);
    [[nodiscard]] ShaderView* shader(NodeId id);
    void resize(Viewport viewport);
    void set_environment(LayoutEnvironment environment);

    SignalId create_signal(Literal value);
    void bind_signal(NodeId id, PropertyId property, SignalId signal);
    void set_signal(SignalId signal, Literal value);

    void on(NodeId id, EventKind event, EventHandler handler);
    void set_subtree_inactive(NodeId id, bool inactive);
    [[nodiscard]] bool is_interactive(NodeId id) const;
    // Events dispatch synchronously and commit once after their handlers.
    // A missing or ambiguous role/name match returns false without a commit.
    bool click_by_role(Role role, std::string_view name);
    void click_node(NodeId id);
    void input_text(NodeId id, std::string_view text);
    void scroll_node(NodeId id, float dx, float dy);

    // Rich events bubble from the hit/focused node until consumed.
    // Pointer positions are logical host coordinates relative to the content origin.
    void on_input_event(NodeId id, InputHandler handler);
    // Pass kNoNode to clear rich input focus. Focus changes bubble from their target.
    bool focus_input(NodeId id);
    [[nodiscard]] NodeId hit_test(float x, float y) const;
    // Cursor metadata is delivered alongside the render batch by the scene
    // binding. It does not create a render operation.
    void set_cursor(NodeId id, CursorStyle style);
    [[nodiscard]] CursorStyle cursor_at(float x, float y) const;
    [[nodiscard]] bool has_pointer_capture() const;
    // Native hosts pass false to let the OS own text translation and IME.
    bool key_event(KeyEvent event, bool text_fallback = true, NodeId native_focus = kNoNode);
    bool pointer_event(PointerEvent event);
    bool wheel_event(float x, float y, WheelEvent event);
    bool context_menu(float x, float y);
    bool context_menu(NodeId native_focus = kNoNode);
    bool drop_event(DropEvent event);
    // Returns an isolated in-memory clipboard. A retained service can outlive
    // the simulator that created it.
    [[nodiscard]] Transfer transfer();

    // An empty binding detaches the client. Focus is explicitly driven by the
    // simulator and is independent of any virtual agent focus.
    void bind_text_input(NodeId id, std::shared_ptr<const TextInputClient> client);
    bool focus_text_input(NodeId id);
    [[nodiscard]] std::shared_ptr<const TextInputClient> focused_text_input() const;
    // Routes translated text before applying an unconsumed step to the focused client.
    bool step_text_input(TextInputStep step);

    [[nodiscard]] SimClock& clock() noexcept;
    [[nodiscard]] const SimClock& clock() const noexcept;

    // The trusted view and sidecar are retained by the bridge. Mounts connect
    // live host state and checked dispatch callbacks to this simulator.
    void attach_agent(std::string_view trusted_view_hir, std::string_view sidecar,
                      AgentHost host = {});
    void attach_agent(const ViewHirUnit& trusted_view, std::string_view sidecar,
                      AgentHost host = {});
    void detach_agent() noexcept;
    [[nodiscard]] bool has_agent() const noexcept;
    [[nodiscard]] AgentBridge& agent();
    [[nodiscard]] const AgentBridge& agent() const;

    AgentHandle mount_agent(AgentMount mount);
    // Convenience overload for setting AgentMount::text_target.
    AgentHandle mount_agent(AgentMount mount, NodeId text_target);
    bool unmount_agent(AgentHandle handle);
    [[nodiscard]] std::optional<GhostPreviewOverlay> ghost_preview() const;
    bool cancel_ghost_preview();
    void record_agent_change(AgentHandle handle, std::optional<Literal> previous,
                             std::optional<Literal> value, ChangeMeta change);
    void record_agent_removal(AgentHandle item, AgentHandle collection, ChangeMeta change);

    [[nodiscard]] std::string snapshot();
    [[nodiscard]] std::string query(const AgentQuery& request, std::stop_token cancel = {});
    [[nodiscard]] std::string query(std::string_view request, std::stop_token cancel = {});
    [[nodiscard]] std::string act(std::string_view request, std::stop_token cancel = {});
    [[nodiscard]] std::string observe(uint64_t after_id = 0);
    [[nodiscard]] std::string history();
    [[nodiscard]] std::string undo_source(UndoSource source, std::stop_token cancel = {});

    [[nodiscard]] MountBatch commit();
    // Measure component updates and the resulting layout/mount commit together.
    [[nodiscard]] MountBatch frame(const std::function<void()>& update);
    [[nodiscard]] double frame_ms() const noexcept;
    [[nodiscard]] bool frame_within_budget() const noexcept;
    [[nodiscard]] MountBatch last_batch() const;
    void clear_trace() noexcept;
    [[nodiscard]] const FrameTrace& trace() const noexcept;
    [[nodiscard]] std::string trace_json() const;
    [[nodiscard]] size_t last_commit_mount_ops() const noexcept;
    [[nodiscard]] size_t last_commit_relayout_nodes() const noexcept;
    [[nodiscard]] size_t last_commit_repaint_layers() const noexcept;
    [[nodiscard]] size_t last_commit_composite_ops() const noexcept;
    [[nodiscard]] size_t frame_heap_allocs() const noexcept;
    [[nodiscard]] bool has_layout_overflow() const noexcept;
    [[nodiscard]] bool has_overlapping_hitboxes() const noexcept;
    void set_virtual_accessibility(NodeId surface, VirtualAccessibilityProvider provider);
    [[nodiscard]] bool assistive_tech_active() const noexcept;
    void set_assistive_tech_active(bool active);
    [[nodiscard]] std::string accessibility_tree_json() const;
    [[nodiscard]] const LayoutPipeline& layout() const noexcept;
    [[nodiscard]] ShapedText measure_text(std::string_view text, FontToken font,
                                          float size, float width);

private:
    friend class DockArea;

    // Detach disjoint subtrees and leave input notifications queued.
    void detach_nodes(std::span<const NodeId> roots);
    void flush_input_events();

    struct State;
    std::unique_ptr<State> state_;
};

// Writes one JSON trace record for the last commit, including elapsed wall time.
void write_trace(std::ostream& out, const SimWindow& sim);

} // namespace kova::ui

namespace kova::ui_host {

// Bind a mounted scene to the host on its UI thread. On Win32 and GTK the
// native window must already exist. An empty pointer clears the binding.
bool bind_input(MacOsNativeHost& host, std::weak_ptr<ui::SimWindow> scene);
bool bind_input(Win32NativeHost& host, std::weak_ptr<ui::SimWindow> scene);
bool bind_input(Gtk4NativeHost& host, std::weak_ptr<ui::SimWindow> scene);

// Pass a borrowed NSPasteboard for an isolated or application-owned clipboard.
// The default is AppKit's general clipboard.
[[nodiscard]] ui::Transfer host_transfer(MacOsNativeHost& host, void* pasteboard = nullptr);
bool bind_drop_target(MacOsNativeHost& host, std::weak_ptr<ui::SimWindow> scene,
                      std::span<const std::string_view> custom_mimes = {});
// Arm the next primary-button drag. Empty data clears the source.
bool set_drag_data(MacOsNativeHost& host, const ui::TransferData& data);

// The default is the clipboard belonging to the host's display.
[[nodiscard]] ui::Transfer host_transfer(Gtk4NativeHost& host, void* clipboard = nullptr);
bool bind_drop_target(Gtk4NativeHost& host, std::weak_ptr<ui::SimWindow> scene);
bool set_drag_data(Gtk4NativeHost& host, const ui::TransferData& data);

[[nodiscard]] ui::Transfer host_transfer(Win32NativeHost& host);
bool bind_drop_target(Win32NativeHost& host, std::weak_ptr<ui::SimWindow> scene);
bool set_drag_data(Win32NativeHost& host, const ui::TransferData& data);

} // namespace kova::ui_host

// The application passes a borrowed pointer to a UI-thread Transfer endpoint
// when passing x.ui.Transfer. Each operation returns an independently owned
// ticket which can outlive the endpoint and be polled or discarded.
extern "C" {
uintptr_t kova_transfer_write(const kova::ui::Transfer* endpoint, const uint8_t* data, size_t size) noexcept;
uintptr_t kova_transfer_read(const kova::ui::Transfer* endpoint) noexcept;
int64_t kova_transfer_poll(uintptr_t ticket) noexcept;
int32_t kova_transfer_copy(uintptr_t ticket, uint8_t* out, size_t size) noexcept;
void kova_transfer_destroy(uintptr_t ticket) noexcept;
}
