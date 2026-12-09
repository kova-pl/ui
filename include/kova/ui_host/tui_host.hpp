#pragma once

#include "kova/ui/agent_bridge.hpp"
#include "kova/ui/layout_pipeline.hpp"

namespace kova::ui_host {

struct CellRect {
    int x = 0, y = 0, w = 0, h = 0;
    bool operator==(const CellRect&) const = default;
};

struct CellColor {
    enum class Kind : uint8_t { Default, Indexed, Rgb };
    Kind kind = Kind::Default;
    uint32_t value = 0;

    static constexpr CellColor indexed(uint8_t index) { return {Kind::Indexed, index}; }
    static constexpr CellColor rgb(uint32_t rgb) { return {Kind::Rgb, rgb & 0xffffff}; }
    bool operator==(const CellColor&) const = default;
};

struct CellStyle {
    CellColor fg, bg;
    bool inverse = false;
    bool operator==(const CellStyle&) const = default;
};

struct Cell {
    std::string grapheme = " ";
    CellStyle style;
    // A wide grapheme occupies one leading cell and one continuation (width 0).
    uint8_t width = 1;
    bool operator==(const Cell&) const = default;
};

class CellGrid {
public:
    static constexpr int max_extent = 1024;
    CellGrid(int columns, int rows);

    [[nodiscard]] int columns() const noexcept { return columns_; }
    [[nodiscard]] int rows() const noexcept { return rows_; }
    [[nodiscard]] CellRect bounds() const noexcept { return {0, 0, columns_, rows_}; }
    [[nodiscard]] const Cell& at(int x, int y) const;

    void fill(CellRect area, CellStyle style = {});
    void box(CellRect area, CellRect clip, CellStyle style = {});
    // Wraps at area.w, clips to clip, and never draws half a wide grapheme.
    void text(CellRect area, CellRect clip, std::string_view utf8, CellStyle style = {});
    // Positive rows move the contents up, negative rows move them down.
    void scroll(CellRect area, int rows, CellStyle blank = {});
    [[nodiscard]] std::string plain_text() const;
    static ui::ShapedText measure(std::string_view text, uint32_t font, float size, float width);

private:
    Cell& cell(int x, int y);
    void erase(int x, int y);
    void put(int x, int y, std::string_view grapheme, uint8_t width, CellStyle style, CellRect clip);

    int columns_, rows_;
    std::vector<Cell> cells_;
};

// Returns the byte offset of the last UTF-8 grapheme (zero for empty input).
[[nodiscard]] size_t previous_tui_grapheme(std::string_view text);

enum class TuiPalette { Ansi256, TrueColor };

class TuiAnsiEmitter {
public:
    explicit TuiAnsiEmitter(TuiPalette palette = TuiPalette::Ansi256) : palette_(palette) {}
    // The initial frame and the first frame after resize clear the screen.
    [[nodiscard]] std::string emit(const CellGrid& frame);
    void invalidate() noexcept { previous_.reset(); }

private:
    TuiPalette palette_;
    std::optional<CellGrid> previous_;
};

enum class TuiKey : uint8_t {
    None, Text, Tab, Enter, Space, Escape, Backspace, Delete, Up, Down, Left, Right,
    Home, End, PageUp, PageDown, Insert,
};
enum class TuiEventKind : uint8_t { Key, Paste, PointerDown, PointerUp, PointerMove, Wheel, FocusIn, FocusOut };

struct TuiEvent {
    TuiEventKind kind = TuiEventKind::Key;
    TuiKey key = TuiKey::None;
    std::string text;
    bool shift = false, alt = false, ctrl = false;
    int x = 0, y = 0; // Zero-based cell coordinates.
    int button = 0; // 1 = left, 2 = middle, 3 = right.
    int scroll_x = 0, scroll_y = 0;
};

class TuiInputParser {
public:
    // Byte-stream decoder. Retains incomplete sequences across reads.
    [[nodiscard]] std::vector<TuiEvent> feed(std::string_view bytes);
    // At EOF this discards incomplete sequences. Between reads, call only
    // when escape_pending() is still true after the terminal escape timeout.
    [[nodiscard]] std::vector<TuiEvent> flush();
    [[nodiscard]] bool escape_pending() const noexcept { return !in_paste_ && pending_ == "\x1b"; }
    [[nodiscard]] bool in_paste() const noexcept { return in_paste_; }

private:
    std::string pending_, paste_;
    bool in_paste_ = false, paste_overflow_ = false;
};

using TuiAgentBridge = ui::AgentBridge;

struct TuiNodeBehavior {
    std::optional<bool> focusable;
    bool disabled = false;
    bool read_only = false;
    bool dismissible = true;
    bool trap_focus = false; // Dialog roles also trap focus.
    ui::NodeId return_focus = ui::kNoNode;
    bool popup = false; // A non-modal popup also handles Escape and outside press.
};

enum class TuiAction : uint8_t { Key, Text, Activate, Dismiss, Pointer, Scroll };
// Return true when the controller handled the action. Dismiss handlers update
// the layout and present it again when a popup closes.
using TuiDispatch = std::function<bool(ui::NodeId, TuiAction, const TuiEvent&, ui::ChangeMeta)>;

class TuiNativeHost {
public:
    // cell_size converts logical layout units to columns and lines.
    TuiNativeHost(int columns, int rows, ui::Viewport cell_size = {1, 1});
    ~TuiNativeHost();
    TuiNativeHost(const TuiNativeHost&) = delete;
    TuiNativeHost& operator=(const TuiNativeHost&) = delete;

    // The layout must remain alive during the call. The host copies the frame
    // and interaction geometry, so the layout may then change independently.
    void present(const ui::LayoutPipeline& layout);
    // Apply an incremental MountBatch directly via the shared HostSceneCore.
    void apply(ui::MountBatch batch);
    void resize(int columns, int rows);
    void set_behavior(ui::NodeId node, TuiNodeBehavior behavior);
    void set_dispatch(TuiDispatch dispatch);
    void set_ime_composing(bool active) noexcept;
    [[nodiscard]] ui::NodeId focused_node() const noexcept;
    [[nodiscard]] bool focus(ui::NodeId node);
    [[nodiscard]] bool handle(const TuiEvent& event);
    [[nodiscard]] CellGrid frame() const;
    // Call after the complete frame has been written to the terminal and
    // flushed. Approval acceptance requires this acknowledgment.
    void acknowledge_frame();

    // Without an allow callback, an interactive session can wait on the
    // terminal UI thread's Ctrl-Y/Ctrl-N response. Call act/query on a worker
    // in that mode. Controller callbacks follow the embedder's threading rules.
    TuiAgentBridge& install_agent_bridge(std::string_view hir, std::string_view sidecar,
                                        ui::AgentHost host = {}, bool interactive = false);
    [[nodiscard]] TuiAgentBridge* agent_bridge() noexcept;
    // Logical disclosures without a visual node can mount directly on the bridge.
    ui::AgentHandle mount_agent_node(ui::NodeId node, ui::AgentMount mount);
    [[nodiscard]] std::optional<std::string> confirmation() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kova::ui_host
