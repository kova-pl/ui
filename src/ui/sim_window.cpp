#include "kovar/ui/accessibility_json.hpp"
#include "kovar/ui/sim_window.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <stdexcept>
#include <ostream>
#include <sstream>
#include <set>
#include <unordered_map>
#include <utility>
#include <variant>

namespace kovar::ui {

bool TextInputClient::complete() const noexcept {
    return replace_text && set_marked_text && unmark_text && insert_newline &&
           delete_backward && delete_forward && selection && marked_range &&
           text_for_range && bounds_for_range && character_index_at;
}

bool TextInputClient::composing() const {
    const auto mark = marked_range();
    return mark && mark->start < mark->end;
}

std::optional<Rect> TextInputClient::caret_bounds() const {
    const auto caret = selection().focus;
    return bounds_for_range({caret, caret});
}

bool TextInputClient::cancel_composition() const {
    if (!composing()) return false;
    set_marked_text(std::nullopt, {}, {});
    return true;
}

namespace {

using namespace view_backend;
using enum CodecId;

void require(bool valid, const char* message) {
    if (!valid) throw std::invalid_argument(message);
}

size_t event_index(EventKind kind) {
    const auto index = static_cast<size_t>(kind);
    require(index < 3, "invalid SimWindow event kind");
    return index;
}

uint32_t low(const Literal& v) { return static_cast<uint32_t>(v.bits); }

Composite parse_transform(std::string_view text, Composite c) {
    c.a = c.d = 1;
    c.b = c.c = c.tx = c.ty = 0;
    if (text.empty() || text == "none") return c;
    require(text.starts_with("matrix(") && text.ends_with(')'), "invalid HIR affine transform");
    text.remove_prefix(7);
    text.remove_suffix(1);
    for (float* value : {&c.a, &c.b, &c.c, &c.d, &c.tx, &c.ty}) {
        const auto start = text.find_first_not_of(" \t");
        require(start != text.npos, "missing HIR affine component");
        text.remove_prefix(start);
        const auto result = std::from_chars(text.data(), text.data() + text.size(), *value);
        require(result.ec == std::errc{}, "invalid HIR affine component");
        text.remove_prefix(static_cast<size_t>(result.ptr - text.data()));
        const auto next = text.find_first_not_of(" \t");
        text = next == text.npos ? std::string_view{} : text.substr(next);
        if (value != &c.ty) {
            require(text.starts_with(','), "missing HIR affine separator");
            text.remove_prefix(1);
        }
    }
    require(text.empty(), "trailing HIR affine transform content");
    return c;
}

void check_property(PropertyId property, DirtyTier tier, const Literal& value) {
    const auto* schema = property_schema(property);
    require(schema && schema->codec_id == value.codec_id && schema->dirty_tier == tier,
            "invalid HIR property codec or dirty tier");
}

template<class T>
T style_enum(uint32_t tag, T last) {
    require(tag <= static_cast<uint32_t>(last), "invalid HIR style enum");
    return static_cast<T>(tag);
}

CursorStyle cursor_style(const Literal& value) {
    require(value.bits <= static_cast<uint64_t>(CursorStyle::NotAllowed), "invalid HIR cursor style");
    return static_cast<CursorStyle>(value.bits);
}

void apply_style(Style& s, PropertyId property, const Literal& v) {
    using enum PropertyId;
    const auto u = low(v);
    const float f = std::bit_cast<float>(u);
    switch (property) {
    case Transform: s.composite = parse_transform(v.text, s.composite); break;
    case Opacity: s.composite.opacity = f; break;
    case ScrollX: s.composite.scroll_x = f; break;
    case ScrollY: s.composite.scroll_y = f; break;
    case Bg: s.paint.bg = u; break;
    case Color: s.paint.color = u; break;
    case BorderColor: s.paint.border_color = u; break;
    case Shadow: s.paint.shadow = u; break;
    case Radius: s.paint.radius = f; break;
    case Backdrop: s.paint.backdrop = u; break;
    case Width: s.width = f; break;
    case Height: s.height = f; break;
    case MinWidth: s.min_width = f; break;
    case MinHeight: s.min_height = f; break;
    case MaxWidth: s.max_width = f; break;
    case MaxHeight: s.max_height = f; break;
    case Padding: s.padding = Edges::all(f); break;
    case Margin: s.margin = Edges::all(f); break;
    case Gap: s.gap = f; break;
    case Flex: s.flex = f; break;
    case Direction: s.direction = style_enum(u, ui::Direction::ColumnReverse); break;
    case Align: s.align = style_enum(u, ui::Align::Baseline); break;
    case Justify: s.justify = style_enum(u, ui::Justify::SpaceEvenly); break;
    case Display: s.display = style_enum(u, ui::Display::Grid); break;
    case FlexWrap: s.flex_wrap = style_enum(u, ui::FlexWrap::WrapReverse); break;
    case FlexGrow: s.flex_grow = f; break;
    case FlexShrink: s.flex_shrink = f; break;
    case FlexBasis: s.flex_basis = f; break;
    case AlignSelf: s.align_self = style_enum(u, ui::Align::Auto); break;
    case AlignContent: s.align_content = style_enum(u, ui::AlignContent::SpaceEvenly); break;
    case RowGap: s.row_gap = f; break;
    case ColumnGap: s.column_gap = f; break;
    case Order: s.order = std::bit_cast<int32_t>(u); break;
    case FontVariantNumeric:
        s.font_variant_numeric = style_enum(u, ui::FontVariantNumeric::TabularNums);
        break;
    case GridTemplateColumns: case GridTemplateRows: {
        auto& tracks = property == GridTemplateColumns ? s.grid_template_columns : s.grid_template_rows;
        require(parse_grid_tracks(v.text, &tracks), "invalid HIR grid tracks");
        break;
    }
    case GridColumn: case GridRow: {
        const auto placement = parse_grid_placement(v.text);
        require(placement.has_value(), "invalid HIR grid placement");
        (property == GridColumn ? s.grid_column : s.grid_row) = *placement;
        break;
    }
    case UseSafeArea: s.use_safe_area = u != 0; break;
    case UseKeyboardInset: s.use_keyboard_inset = u != 0; break;
    case Font: s.font_token = u; break;
    case FontSize: s.font_size = f; break;
    case BorderWidth: s.border_width = f; break;
    case WindowDrag: s.window_drag = u != 0; break;
    case Src: case Placeholder: break;
    default: throw std::invalid_argument("HIR structural properties use child bindings");
    }
}

void apply_property(NodeSpec& n, const PropertyWrite& p) {
    check_property(p.property_id, p.dirty_tier, p.value);
    switch (p.property_id) {
    case PropertyId::Text: n.text = p.value.text; break;
    case PropertyId::AccessibilityRole:
        require(p.value.bits <= static_cast<uint8_t>(Role::Paragraph), "invalid HIR accessibility role");
        n.role = static_cast<Role>(p.value.bits);
        break;
    case PropertyId::HeadingLevel:
        require(p.value.bits >= 1 && p.value.bits <= 6, "invalid HIR heading level");
        n.accessibility.heading_level = static_cast<uint8_t>(p.value.bits);
        break;
    case PropertyId::RoleDescription: n.accessibility.role_description = p.value.text; break;
    case PropertyId::VirtualAccessibility:
        require(p.value.bits == 1 && n.virtual_accessibility &&
                (n.primitive == PrimitiveKind::Canvas || n.primitive == PrimitiveKind::View),
                "unbound HIR virtual accessibility provider");
        break;
    default: apply_style(n.style, p.property_id, p.value); break;
    }
}

void json_string(std::ostream& out, std::string_view value) {
    out << '"';
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char byte : value) {
        if (byte < 32) {
            out << "\\u00" << hex[byte >> 4] << hex[byte & 15];
        } else {
            if (byte == '"' || byte == '\\') out << '\\';
            out << static_cast<char>(byte);
        }
    }
    out << '"';
}

void accessibility_json(std::ostream& out, const SimWindow& window, NodeId id,
                        const VirtualAccessibilityScene* scene = nullptr) {
    const auto& layout = window.layout();
    const auto& n = layout.node(id);
    out << "{\"node_id\":" << id << ",\"role\":";
    json_string(out, role_name(n.role));
    out << ",\"name\":";
    json_string(out, n.name);
    write_accessibility_metadata(out, n.accessibility);
    out << ",\"children\":[";
    bool first = true;
    for (NodeId child = n.first_child; child != kNoNode; child = layout.node(child).next_sibling) {
        if (!window.is_interactive(child)) continue;
        if (!first) out << ',';
        first = false;
        accessibility_json(out, window, child, scene);
    }
    if (scene && scene->active()) {
        for (const auto& fragment : scene->project(id)) {
            if (!first) out << ',';
            first = false;
            write_virtual_accessibility(out, fragment);
        }
    }
    out << "]}";
}

} // namespace

bool transfer_mime_supported(std::string_view mime) noexcept {
    constexpr std::string_view types[] = {"text/html", "text/plain", "text/tab-separated-values",
        "image/png", "image/webp", "image/jpeg"};
    if (std::ranges::find(types, mime) != std::end(types)) return true;
    constexpr std::string_view prefix = "application/x-keel-";
    if (mime == kTransferEnvelope || mime.size() <= prefix.size() || mime.size() > 127 ||
        !mime.starts_with(prefix)) return false;
    return std::ranges::all_of(mime.substr(prefix.size()), [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
    });
}

namespace {
constexpr size_t max_transfer_items = 256, max_transfer_formats = 64;
constexpr uint8_t transfer_magic[] = {'K', 'V', 'T', '1'};

std::optional<size_t> transfer_size(const TransferData& data) {
    if (data.size() > max_transfer_items) return {};
    size_t size = 8;
    for (const auto& item : data) {
        if (item.formats.empty() || item.formats.size() > max_transfer_formats) return {};
        size += 4;
        for (const auto& [mime, bytes] : item.formats) {
            if (!transfer_mime_supported(mime) || bytes.size() > kMaxTransferBytes) return {};
            size += 8 + mime.size() + bytes.size();
            if (size > kMaxTransferBytes) return {};
        }
    }
    return size;
}
} // namespace

std::optional<TransferBytes> encode_transfer(const TransferData& data) {
    const auto size = transfer_size(data);
    if (!size) return {};
    TransferBytes out;
    out.reserve(*size);
    out.insert(out.end(), std::begin(transfer_magic), std::end(transfer_magic));
    const auto put = [&](size_t value) {
        for (unsigned shift = 0; shift < 32; shift += 8)
            out.push_back(static_cast<uint8_t>(value >> shift));
    };
    put(data.size());
    for (const auto& item : data) {
        put(item.formats.size());
        for (const auto& [mime, bytes] : item.formats) {
            put(mime.size());
            put(bytes.size());
            out.insert(out.end(), mime.begin(), mime.end());
            out.insert(out.end(), bytes.begin(), bytes.end());
        }
    }
    return out;
}

std::optional<TransferData> decode_transfer(std::span<const uint8_t> bytes) {
    if (bytes.size() < 8 || bytes.size() > kMaxTransferBytes ||
        !std::ranges::equal(bytes.first(4), transfer_magic)) return {};
    bytes = bytes.subspan(4);
    const auto take_u32 = [&]() -> std::optional<uint32_t> {
        if (bytes.size() < 4) return {};
        const uint32_t value = bytes[0] | uint32_t{bytes[1]} << 8 |
            uint32_t{bytes[2]} << 16 | uint32_t{bytes[3]} << 24;
        bytes = bytes.subspan(4);
        return value;
    };
    const auto items = take_u32();
    if (!items || *items > max_transfer_items) return {};
    TransferData out(*items);
    for (auto& item : out) {
        const auto count = take_u32();
        if (!count || *count == 0 || *count > max_transfer_formats) return {};
        for (uint32_t index = 0; index < *count; ++index) {
            const auto mime_length = take_u32();
            const auto data_length = take_u32();
            if (!mime_length || !data_length || *mime_length > bytes.size() ||
                *data_length > bytes.size() - *mime_length) return {};
            std::string mime(reinterpret_cast<const char*>(bytes.data()), *mime_length);
            if (!transfer_mime_supported(mime) || item.formats.contains(mime)) return {};
            bytes = bytes.subspan(*mime_length);
            item.formats.emplace(std::move(mime), TransferBytes(bytes.begin(), bytes.begin() + *data_length));
            bytes = bytes.subspan(*data_length);
        }
    }
    if (!bytes.empty()) return {};
    return out;
}

struct SimClock::State {
    static constexpr uint64_t max_callbacks_per_drive = 512;
    using Key = std::pair<uint64_t, uint64_t>;

    uint64_t now = 0;
    uint64_t next_id = 0;
    bool driving = false;
    bool callback_limit_reached = false;
    std::map<Key, TimerCallback> timers;
    std::unordered_map<uint64_t, Key> by_id;

    static uint64_t saturated_add(uint64_t value, uint64_t delta) {
        return delta > std::numeric_limits<uint64_t>::max() - value
            ? std::numeric_limits<uint64_t>::max()
            : value + delta;
    }

    struct Drive {
        explicit Drive(State& state) : state(state) {
            require(!state.driving, "a SimClock callback cannot drive its own clock");
            state.driving = true;
        }
        ~Drive() { state.driving = false; }
        State& state;
    };

    bool drain(uint64_t until, bool seek) {
        size_t callbacks = 0;
        while (true) {
            if (timers.empty()) return false;
            auto timer = timers.begin();
            if (timer->first.first > until) return false;
            if (callbacks == max_callbacks_per_drive) return true;
            auto callback = std::move(timer->second);
            const auto key = timer->first;
            timers.erase(timer);
            by_id.erase(key.second);
            if (seek && key.first > now) now = key.first;
            ++callbacks;
            callback();
        }
    }

    bool advance_to(uint64_t target) {
        callback_limit_reached = drain(target, true);
        if (callback_limit_reached) return false;
        now = target;
        return true;
    }
};

SimClock::SimClock(uint64_t start_ms) : state_(std::make_unique<State>()) {
    state_->now = start_ms;
}
SimClock::~SimClock() = default;

uint64_t SimClock::now_ms() const noexcept { return state_->now; }

SimClock::TimerHandle SimClock::schedule(uint64_t delay_ms, TimerCallback callback) {
    require(bool(callback), "SimClock requires a timer callback");
    require(state_->next_id != std::numeric_limits<uint64_t>::max(), "SimClock timer IDs exhausted");
    const auto id = state_->next_id++;
    const auto deadline = State::saturated_add(state_->now, delay_ms);
    const State::Key key{deadline, id};
    state_->timers.emplace(key, std::move(callback));
    state_->by_id.emplace(id, key);
    return {id};
}

bool SimClock::cancel(TimerHandle handle) {
    const auto found = state_->by_id.find(handle.id);
    if (found == state_->by_id.end()) return false;
    state_->timers.erase(found->second);
    state_->by_id.erase(found);
    return true;
}

void SimClock::advance(uint64_t delta_ms) {
    State::Drive drive(*state_);
    (void)state_->advance_to(State::saturated_add(state_->now, delta_ms));
}

uint64_t SimClock::settle(uint64_t max_budget_ms) {
    State::Drive drive(*state_);
    const auto start = state_->now;
    const auto limit = State::saturated_add(start, max_budget_ms);
    state_->callback_limit_reached = state_->drain(limit, true);
    if (!state_->callback_limit_reached && !state_->timers.empty() && limit > state_->now)
        state_->now = limit;
    return state_->now > start ? state_->now - start : 0;
}

bool SimClock::is_quiescent() const noexcept { return state_->timers.empty(); }

bool SimClock::callback_limit_reached() const noexcept { return state_->callback_limit_reached; }

void SimClock::film(uint64_t duration_ms, uint64_t step_ms, const FilmSample& sample) {
    require(step_ms != 0, "SimClock film step must be positive");
    require(bool(sample), "SimClock film requires a sampler");
    State::Drive drive(*state_);
    if (!state_->advance_to(state_->now)) return;
    sample(0);
    for (uint64_t elapsed = 0; elapsed < duration_ms;) {
        const auto step = std::min(step_ms, duration_ms - elapsed);
        if (!state_->advance_to(State::saturated_add(state_->now, step))) return;
        elapsed += step;
        sample(elapsed);
    }
}

struct SimWindow::State {
    using Unit = std::shared_ptr<const ViewHirUnit>;
    using SubscriptionId = uint64_t;

    struct Signal {
        Literal value;
        std::set<SubscriptionId> subscriptions;
    };
    struct ProposedSignal {
        SignalId id;
        const Literal& value;
    };
    struct Expression {
        Unit unit;
        std::vector<ExprInstruction> code;
        std::vector<SignalId> dependencies;
    };
    struct Property {
        PropertyId id;
        DirtyTier tier;
        Expression expression;
    };
    struct Group {
        ChildKind kind;
        uint32_t then_template, else_template, template_id, slot, depth;
        Expression expression;
        std::vector<uint64_t> path;
        std::vector<uint64_t> keys;
        std::vector<std::vector<NodeId>> roots;
    };
    struct NodeState {
        std::array<std::shared_ptr<EventHandler>, 3> handlers;
        std::shared_ptr<InputHandler> input_handler;
        std::optional<CursorStyle> cursor;
        std::vector<std::pair<uint32_t, CallbackImport>> events;
        std::vector<SubscriptionId> subscriptions;
        std::vector<Group> groups;
        std::shared_ptr<const TextInputClient> text_input;
        bool hir = false;
    };
    struct InputCallbacks {
        NodeId node;
        std::shared_ptr<InputHandler> handler;
        std::optional<CallbackImport> import;
    };
    struct PendingPointerCancel {
        PointerEvent event;
        std::vector<InputCallbacks> route;
    };
    struct EndDispatch {
        bool& active;
        ~EndDispatch() { active = false; }
    };
    struct Subscription {
        NodeId node;
        std::optional<Property> property;
        size_t group = 0;
    };
    struct PlannedGroup;
    struct PlannedNode {
        NodeSpec spec;
        std::optional<CursorStyle> cursor;
        std::unique_ptr<ShaderView> shader;
        std::vector<Property> properties;
        std::vector<std::pair<uint32_t, CallbackImport>> events;
        std::vector<PlannedGroup> groups;
    };
    struct PlannedGroup {
        Group group;
        std::vector<std::vector<PlannedNode>> instances;
    };
    struct GroupSyncPlan {
        std::vector<uint64_t> keys;
        std::vector<std::vector<NodeId>> roots;
        std::vector<std::optional<std::vector<PlannedNode>>> incoming;
        std::vector<NodeId> obsolete;
        std::set<NodeId> previous_roots;
    };
    struct SignalUpdate {
        SubscriptionId subscription;
        std::variant<std::string, Style, CursorStyle, GroupSyncPlan> value;
    };

    State(Viewport viewport, TextMeasure measure, TextBackend backend, Viewport quantum)
        : layout(viewport, 256, measure, backend, quantum), clock(0) {}

    LayoutPipeline layout;
    double frame_ms = 0;
    FrameTrace last_trace;
    std::set<NodeId> dirty_cursors;
    bool updating_frame = false;
    MountBatch finish_frame(SimWindow& sim, std::chrono::steady_clock::time_point start) {
        flush_input_events(sim);
        auto batch = layout.commit();
        last_trace = layout.trace();
        last_trace.composite_ops += dirty_cursors.size();
        dirty_cursors.clear();
        frame_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        return batch;
    }
    SimClock clock;
    NodeId text_focus = kNoNode;
    NodeId input_focus = kNoNode;
    NodeId notified_input_focus = kNoNode;
    std::vector<InputCallbacks> pending_blur;
    NodeId pointer_hover = kNoNode;
    NodeId drop_hover = kNoNode;
    std::shared_ptr<TransferData> clipboard;
    NodeId pointer_capture = kNoNode;
    PointerButton capture_button = PointerButton::None;
    std::optional<PendingPointerCancel> pending_pointer_cancel;
    HirHostBindings host;
    std::shared_ptr<AgentBridge> agent;
    uint64_t next_agent_generation = 1;
    std::unordered_map<NodeId, NodeState> runtime;
    std::vector<Signal> signals;
    std::unordered_map<SubscriptionId, Subscription> subscriptions;
    SubscriptionId next_subscription = 1;
    bool dispatching = false;

    Signal& signal(SignalId id) {
        require(id != 0 && id <= signals.size(), "unknown SimWindow signal");
        return signals[id - 1];
    }

    Expression expression(Unit unit, const std::vector<ExprInstruction>& code);
    Literal evaluate(const Expression& e, const ProposedSignal* proposed);
    std::vector<uint64_t> keys(const Group& group, const ProposedSignal* proposed);
    std::vector<PlannedNode> plan_template(Unit unit, const ViewTemplate& view,
                                           const std::vector<uint64_t>& path, uint32_t depth,
                                           const ProposedSignal* proposed = nullptr);
    std::vector<PlannedNode> plan_instance(const Group& group, uint64_t key, const ProposedSignal* proposed);
    PlannedNode plan_node(Unit unit, const ViewTemplate& view, uint32_t index,
                          const std::vector<uint64_t>& path, uint32_t depth, const ProposedSignal* proposed);
    std::vector<NodeId> mount_nodes(NodeId parent, NodeId before, std::vector<PlannedNode> plans);
    void subscribe(NodeId id, std::optional<Property> property, size_t group = 0);
    void forget(NodeId id);
    void clear_capture_if_inactive();
    void invalidate_input_focus(std::span<const NodeId> subtrees);
    std::optional<GroupSyncPlan> plan_sync_group(const Group& group, const ProposedSignal* proposed = nullptr);
    void apply_sync_group(NodeId parent, size_t index, GroupSyncPlan plan);
    void dispatch(SimWindow& sim, SimEvent event);
    std::optional<uint32_t> hir_input_event(BuiltinEventId kind) const;
    InputCallbacks input_callbacks(NodeId id, std::optional<uint32_t> event_id) const;
    std::vector<InputCallbacks> input_route(NodeId id, BuiltinEventId kind) const;
    bool dispatch_input(SimWindow& sim, NodeId id, BuiltinEventId kind, const InputEvent& event);
    void dispatch_input_route(SimWindow& sim, const std::vector<InputCallbacks>& route, const InputEvent& event);
    void flush_input_events(SimWindow& sim);
    std::optional<bool> step_text_input(SimWindow& sim, TextInputStep step,
                                        std::chrono::steady_clock::time_point start);
    NodeId key_target(const SimWindow& sim, NodeId native_focus) const;
};

SimWindow::State::Expression SimWindow::State::expression(Unit unit, const std::vector<ExprInstruction>& code) {
    Expression e{std::move(unit), code, {}};
    for (const auto& instruction : code) {
        if (instruction.op == ExprOp::ReadSignal) {
            const auto& field = e.unit->field_imports.at(instruction.import_idx);
            require(field.codec_id == SignalHandle8 && bool(host.resolve_signal), "unbound HIR signal import");
            const auto id = host.resolve_signal(field);
            (void)signal(id);
            if (std::find(e.dependencies.begin(), e.dependencies.end(), id) == e.dependencies.end()) {
                e.dependencies.push_back(id);
            }
            // Cache the resolved signal handle in the executable expression.
            e.code[&instruction - code.data()].import_idx = id;
        }
    }
    return e;
}

Literal SimWindow::State::evaluate(const Expression& e, const ProposedSignal* proposed) {
    using enum ExprOp;
    std::vector<ui::Literal> stack;
    stack.reserve(e.code.size());
    for (const auto& op : e.code) {
        switch (op.op) {
        case Literal: stack.push_back(op.value); break;
        case ReadField: {
            require(bool(host.read_field), "unbound HIR field import");
            const auto& import = e.unit->field_imports.at(op.import_idx);
            auto value = host.read_field(import);
            require(value.codec_id == import.codec_id && value.codec_id != SignalHandle8,
                    "invalid HIR field codec");
            stack.push_back(std::move(value));
            break;
        }
        case ReadSignal:
            stack.push_back(proposed && proposed->id == op.import_idx ? proposed->value : signal(op.import_idx).value);
            break;
        case DispatchThunk: {
            const auto& import = e.unit->callback_imports.at(op.import_idx);
            require(import.role != CallbackRole::EventVoid && host.thunk_arity && host.call_thunk,
                    "unbound HIR thunk import");
            const auto arity = host.thunk_arity(import);
            require(arity <= stack.size(), "HIR thunk argument underflow");
            const auto first = stack.size() - arity;
            auto result = host.call_thunk(import, std::span<const ui::Literal>(stack).subspan(first));
            stack.resize(first);
            stack.push_back(std::move(result));
            break;
        }
        default: apply_literal_operator(op.op, stack); break;
        }
    }
    require(stack.size() == 1, "HIR expression must produce one result");
    return std::move(stack.back());
}

std::vector<uint64_t> SimWindow::State::keys(const Group& g, const ProposedSignal* proposed) {
    if (g.kind == ChildKind::Node || g.kind == ChildKind::View) return {0};
    const auto value = evaluate(g.expression, proposed);
    if (g.kind == ChildKind::When) {
        require(value.codec_id == Bool, "HIR When condition must be Bool");
        if (value.bits) return {1};
        return g.else_template == kNoIndex ? std::vector<uint64_t>{} : std::vector<uint64_t>{0};
    }
    require(value.codec_id == U32, "HIR Each count must be U32");
    const uint32_t count = low(value);
    if (count == 0) return {};
    require(bool(host.item_keys), "HIR Each needs stable host keys");
    auto order = host.item_keys({g.expression.unit->view_id, g.template_id, g.slot, g.path}, count);
    require(order.size() == count, "HIR Each key count mismatch");
    const std::set<uint64_t> unique(order.begin(), order.end());
    require(unique.size() == order.size(), "duplicate HIR Each key");
    return order;
}

std::vector<SimWindow::State::PlannedNode> SimWindow::State::plan_template(
    Unit unit, const ViewTemplate& view, const std::vector<uint64_t>& path, uint32_t depth,
    const ProposedSignal* proposed) {
    std::vector<bool> referenced(view.nodes.size());
    std::set<uint32_t> slots;
    const auto claim = [&](uint32_t slot) {
        require(slots.insert(slot).second, "duplicate HIR structural slot");
    };
    for (const auto& n : view.nodes) {
        claim(n.structural_slot_id);
        for (const auto& child : n.children) {
            if (child.kind != ChildKind::Node) {
                claim(child.structural_slot_id);
                continue;
            }
            require(child.index < referenced.size() && !referenced[child.index], "invalid HIR node graph");
            referenced[child.index] = true;
        }
    }
    std::vector<PlannedNode> roots;
    for (uint32_t i = 0; i < view.nodes.size(); ++i) {
        if (!referenced[i]) roots.push_back(plan_node(unit, view, i, path, depth, proposed));
    }
    // A cycle has no root, but may coexist with other rooted components.
    size_t edges = 0;
    for (const auto& n : view.nodes) {
        edges += std::count_if(n.children.begin(), n.children.end(), [](const ChildBinding& c) {
            return c.kind == ChildKind::Node;
        });
    }
    size_t visited_edges = 0;
    const auto count = [&](const auto& self, const PlannedNode& n) -> void {
        for (const auto& group : n.groups) {
            if (group.group.kind != ChildKind::Node) continue;
            ++visited_edges;
            self(self, group.instances.front().front());
        }
    };
    for (const auto& n : roots) count(count, n);
    require(edges == visited_edges, "cycle in HIR node graph");
    return roots;
}

std::vector<SimWindow::State::PlannedNode> SimWindow::State::plan_instance(
    const Group& g, uint64_t key, const ProposedSignal* proposed) {
    auto unit = g.expression.unit;
    auto path = g.path;
    uint32_t target = g.then_template;
    if (g.kind == ChildKind::When && key == 0) target = g.else_template;
    if (g.kind == ChildKind::Each) path.push_back(key);
    if (g.kind == ChildKind::View) {
        require(bool(host.resolve_child), "unbound HIR child view import");
        const auto& import = unit->child_imports.at(target);
        const auto* child = host.resolve_child(import);
        require(child && child->view_id == import.child_view_id && child->schema == kViewHirSchema &&
                !child->templates.empty(), "invalid HIR child view import");
        unit = std::make_shared<ViewHirUnit>(*child);
        target = unit->templates.front().template_id;
    }
    const auto view = std::find_if(unit->templates.begin(), unit->templates.end(),
                                   [=](const ViewTemplate& t) { return t.template_id == target; });
    require(view != unit->templates.end(), "unknown HIR child template");
    return plan_template(unit, *view, path, g.depth, proposed);
}

SimWindow::State::PlannedNode SimWindow::State::plan_node(
    Unit unit, const ViewTemplate& view, uint32_t index, const std::vector<uint64_t>& path, uint32_t depth,
    const ProposedSignal* proposed) {
    require(depth <= kMaxViewDepth, "HIR exceeds maximum view depth");
    const auto& n = view.nodes.at(index);
    require(n.primitive <= PrimitiveKind::Overlay, "unknown HIR primitive");
    PlannedNode plan;
    plan.spec.primitive = n.primitive;
    plan.spec.structural_slot_id = n.structural_slot_id;
    plan.spec.boundary_flags = n.boundary_flags;
    if (host.accessibility) {
        auto a = host.accessibility({unit->view_id, view.template_id, n.structural_slot_id, path});
        plan.spec.role = a.role;
        plan.spec.accessibility = std::move(a.metadata);
        plan.spec.virtual_accessibility = std::move(a.virtual_accessibility);
        plan.spec.name = std::move(a.name);
    }
    const auto apply = [&](const PropertyWrite& p) {
        if (p.property_id == PropertyId::Cursor) {
            check_property(p.property_id, p.dirty_tier, p.value);
            plan.cursor = cursor_style(p.value);
        } else {
            apply_property(plan.spec, p);
        }
    };
    if (n.style_idx != kNoIndex) {
        for (const auto& p : unit->style_constants.at(n.style_idx).props) apply(p);
    }
    const Literal* shader_source = nullptr;
    const Literal* shader_uniforms = nullptr;
    for (const auto& p : n.props) {
        if (p.property_id == PropertyId::ShaderSource || p.property_id == PropertyId::ShaderUniforms) {
            check_property(p.property_id, p.dirty_tier, p.value);
            auto*& value = p.property_id == PropertyId::ShaderSource ? shader_source : shader_uniforms;
            require(!value, "duplicate shader property");
            value = &p.value;
        } else {
            apply(p);
        }
    }
    require(!shader_uniforms || shader_source, "shader uniforms without a source");
    if (shader_source) {
        require(n.primitive == PrimitiveKind::View, "shader requires a view container");
        if (shader_uniforms) {
            const auto bytes = decode_shader_uniforms(shader_uniforms->text);
            plan.shader = std::make_unique<ShaderView>(shader_source->text, bytes);
        } else {
            plan.shader = std::make_unique<ShaderView>(shader_source->text);
        }
    }
    for (const auto& bag : n.platform_bags) {
        if (bag.platform_mask & PLATFORM_SIM) {
            for (const auto& p : bag.props) apply(p);
        }
    }
    for (const auto& rx : n.rx_bindings) {
        require(rx.property_id < PropertyId::AccessibilityRole, "accessibility properties are static");
        auto e = expression(unit, rx.expression);
        apply({rx.property_id, rx.dirty_tier, evaluate(e, proposed)});
        if (!e.dependencies.empty()) plan.properties.push_back({rx.property_id, rx.dirty_tier, std::move(e)});
    }
    LayoutPipeline::validate_style(plan.spec.style);
    validate_accessibility(plan.spec.role, plan.spec.accessibility.heading_level);
    for (const auto& event : n.event_bindings) {
        const auto& import = unit->callback_imports.at(event.callback_idx);
        const bool legacy = std::ranges::find(host.event_ids, event.event_id) != host.event_ids.end();
        const bool rich = !legacy && event.event_id >= static_cast<uint32_t>(BuiltinEventId::Key) &&
            event.event_id <= static_cast<uint32_t>(BuiltinEventId::TextInput);
        require(import.role == CallbackRole::EventInput ? rich && bool(host.dispatch_input) :
                import.role == CallbackRole::EventVoid && bool(host.dispatch_event),
                "unbound HIR event import");
        plan.events.emplace_back(event.event_id, import);
    }
    for (const auto& child : n.children) {
        Group group{child.kind, child.index, child.else_template, view.template_id,
                    child.structural_slot_id, depth + 1, expression(unit, child.expression), path, {}, {}};
        PlannedGroup children{std::move(group), {}};
        auto& g = children.group;
        require(g.kind <= ChildKind::View, "unknown HIR child binding kind");
        g.keys = keys(g, proposed);
        for (auto key : g.keys) {
            if (g.kind == ChildKind::Node) {
                children.instances.push_back({});
                children.instances.back().push_back(plan_node(unit, view, child.index, path, depth + 1, proposed));
            } else {
                children.instances.push_back(plan_instance(g, key, proposed));
            }
        }
        plan.groups.push_back(std::move(children));
    }
    return plan;
}

void SimWindow::State::subscribe(NodeId id, std::optional<Property> property, size_t group) {
    auto& node = runtime[id];
    const auto subscription = next_subscription++;
    const auto& s = subscriptions.emplace(subscription, Subscription{id, std::move(property), group}).first->second;
    const auto& e = s.property ? s.property->expression : node.groups[group].expression;
    for (auto dependency : e.dependencies) signal(dependency).subscriptions.insert(subscription);
    node.subscriptions.push_back(subscription);
}

std::vector<NodeId> SimWindow::State::mount_nodes(
    NodeId parent, NodeId before, std::vector<PlannedNode> plans) {
    std::vector<NodeId> roots;
    roots.reserve(plans.size());
    for (auto& plan : plans) {
        const NodeId id = layout.create_node(parent, std::move(plan.spec), before);
        if (plan.shader) layout.set_shader(id, std::move(plan.shader));
        roots.push_back(id);
        auto& state = runtime[id];
        state.hir = true;
        state.cursor = plan.cursor;
        state.events = std::move(plan.events);
        for (auto& property : plan.properties) subscribe(id, std::move(property));
        for (auto& child : plan.groups) {
            auto& group = state.groups.emplace_back(std::move(child.group));
            for (auto& instance : child.instances) {
                group.roots.push_back(mount_nodes(id, kNoNode, std::move(instance)));
            }
            if (!group.expression.dependencies.empty()) subscribe(id, {}, state.groups.size() - 1);
        }
    }
    return roots;
}

void SimWindow::State::forget(NodeId id) {
    for (NodeId child = layout.node(id).first_child; child != kNoNode; child = layout.node(child).next_sibling) {
        forget(child);
    }
    dirty_cursors.erase(id);
    if (text_focus == id) text_focus = kNoNode;
    const auto it = runtime.find(id);
    if (it == runtime.end()) return;
    for (auto subscription : it->second.subscriptions) {
        const auto& s = subscriptions.at(subscription);
        const auto& e = s.property ? s.property->expression : it->second.groups[s.group].expression;
        for (auto dependency : e.dependencies) signal(dependency).subscriptions.erase(subscription);
        subscriptions.erase(subscription);
    }
    runtime.erase(it);
}

void SimWindow::State::clear_capture_if_inactive() {
    if (pointer_capture == kNoNode) return;
    NodeId id = pointer_capture;
    if (!layout.contains(id)) {
        pointer_capture = kNoNode;
        capture_button = PointerButton::None;
        return;
    }
    for (; id != kNoNode; id = layout.node(id).parent) {
        if (!layout.node(id).inactive) continue;
        pointer_capture = kNoNode;
        capture_button = PointerButton::None;
        return;
    }
}

void SimWindow::State::invalidate_input_focus(std::span<const NodeId> subtrees) {
    const auto contains = [&](NodeId id) {
        for (; id != kNoNode; id = layout.node(id).parent) {
            if (std::ranges::find(subtrees, id) != subtrees.end()) return true;
        }
        return false;
    };
    if (contains(notified_input_focus)) {
        // Retain the old bubbling route through deactivation or removal.
        pending_blur = input_route(notified_input_focus, BuiltinEventId::Focus);
        notified_input_focus = kNoNode;
    }
    if (contains(input_focus)) input_focus = kNoNode;
}

std::optional<SimWindow::State::GroupSyncPlan> SimWindow::State::plan_sync_group(
    const Group& group, const ProposedSignal* proposed) {
    auto desired = keys(group, proposed);
    if (desired == group.keys) return std::nullopt;

    GroupSyncPlan plan;
    plan.keys = std::move(desired);
    plan.roots.resize(plan.keys.size());
    plan.incoming.resize(plan.keys.size());
    std::unordered_map<uint64_t, size_t> old;
    for (size_t i = 0; i < group.keys.size(); ++i) old.emplace(group.keys[i], i);
    for (size_t i = 0; i < plan.keys.size(); ++i) {
        const auto it = old.find(plan.keys[i]);
        if (it == old.end()) plan.incoming[i] = plan_instance(group, plan.keys[i], proposed);
        else {
            plan.roots[i] = group.roots[it->second];
            old.erase(it);
        }
    }
    for (size_t i = 0; i < group.keys.size(); ++i) {
        const auto& roots = group.roots[i];
        plan.previous_roots.insert(roots.begin(), roots.end());
        if (old.contains(group.keys[i])) plan.obsolete.insert(plan.obsolete.end(), roots.begin(), roots.end());
    }
    return plan;
}

void SimWindow::State::apply_sync_group(NodeId parent, size_t index, GroupSyncPlan plan) {
    auto& state = runtime.at(parent);
    auto& group = state.groups[index];
    // An earlier plan may have changed which roots follow this group.
    NodeId after = kNoNode;
    for (size_t i = index + 1; i < state.groups.size() && after == kNoNode; ++i) {
        for (const auto& instance : state.groups[i].roots) {
            if (!instance.empty()) {
                after = instance.front();
                break;
            }
        }
    }

    // Discard obsolete instances in their previous sibling order.
    for (NodeId id : plan.obsolete) {
        invalidate_input_focus({&id, 1});
        forget(id);
        layout.remove_node(id);
    }
    std::vector<NodeId> ordered;
    const auto append_retained = [&] {
        for (const auto& instance : plan.roots) ordered.insert(ordered.end(), instance.begin(), instance.end());
    };
    for (NodeId id = layout.node(parent).first_child; id != kNoNode; id = layout.node(id).next_sibling) {
        if (id == after) append_retained();
        if (!plan.previous_roots.contains(id)) ordered.push_back(id);
    }
    if (after == kNoNode) append_retained();
    layout.reorder_children(parent, ordered);
    NodeId before = after;
    for (size_t i = plan.keys.size(); i-- > 0;) {
        if (plan.incoming[i]) plan.roots[i] = mount_nodes(parent, before, std::move(*plan.incoming[i]));
        if (!plan.roots[i].empty()) before = plan.roots[i].front();
    }
    group.keys = std::move(plan.keys);
    group.roots = std::move(plan.roots);
    clear_capture_if_inactive();
}

void SimWindow::State::dispatch(SimWindow& sim, SimEvent event) {
    require(!dispatching, "nested SimWindow event");
    const auto it = runtime.find(event.node_id);
    if (it == runtime.end()) return;
    const auto index = event_index(event.kind);
    const auto handler = it->second.handlers[index];
    std::optional<CallbackImport> import;
    if (host.event_ids[index]) {
        const auto match = std::find_if(it->second.events.begin(), it->second.events.end(), [&](const auto& e) {
            return e.first == *host.event_ids[index];
        });
        if (match != it->second.events.end()) import = match->second;
    }

    dispatching = true;
    EndDispatch finish{dispatching};
    if (import) host.dispatch_event(sim, *import, event);
    if (handler && layout.contains(event.node_id)) (*handler)(sim, event);
}

std::optional<uint32_t> SimWindow::State::hir_input_event(BuiltinEventId kind) const {
    const auto event_id = static_cast<uint32_t>(kind);
    if (host.dispatch_input && std::ranges::find(host.event_ids, event_id) == host.event_ids.end())
        return event_id;
    return std::nullopt;
}

SimWindow::State::InputCallbacks SimWindow::State::input_callbacks(
    NodeId id, std::optional<uint32_t> event_id) const {
    InputCallbacks callbacks{.node = id};
    const auto node = runtime.find(id);
    if (node == runtime.end()) return callbacks;
    callbacks.handler = node->second.input_handler;
    if (event_id) {
        const auto match = std::ranges::find(node->second.events, *event_id,
                                            &std::pair<uint32_t, CallbackImport>::first);
        if (match != node->second.events.end() && match->second.role == CallbackRole::EventInput)
            callbacks.import = match->second;
    }
    return callbacks;
}

std::vector<SimWindow::State::InputCallbacks> SimWindow::State::input_route(NodeId id, BuiltinEventId kind) const {
    const auto event_id = hir_input_event(kind);
    std::vector<InputCallbacks> route;
    for (; id != kNoNode; id = layout.node(id).parent)
        route.push_back(input_callbacks(id, event_id));
    return route;
}

void SimWindow::State::dispatch_input_route(SimWindow& sim, const std::vector<InputCallbacks>& route,
                                           const InputEvent& event) {
    dispatching = true;
    EndDispatch finish{dispatching};
    for (const auto& [id, handler, import] : route) {
        if (import && host.dispatch_input(sim, *import, id, event)) return;
        if (handler && (*handler)(sim, id, event)) return;
    }
}

bool SimWindow::State::dispatch_input(SimWindow& sim, NodeId id, BuiltinEventId kind,
                                      const InputEvent& event) {
    require(!dispatching && !updating_frame, "nested SimWindow event");
    if (!sim.is_interactive(id)) return false;
    dispatching = true;
    EndDispatch finish{dispatching};
    const auto event_id = hir_input_event(kind);
    while (sim.is_interactive(id)) {
        const auto parent = layout.node(id).parent;
        const auto callbacks = input_callbacks(id, event_id);
        if (callbacks.import && host.dispatch_input(sim, *callbacks.import, id, event)) return true;
        if (callbacks.handler && sim.is_interactive(id) && (*callbacks.handler)(sim, id, event)) return true;
        id = parent;
    }
    return false;
}

SimWindow::SimWindow(Viewport viewport, TextMeasure measure, TextBackend backend, Viewport quantum)
    : state_(std::make_unique<State>(viewport, measure, backend, quantum)) {}

SimWindow::SimWindow(Viewport viewport, TextMeasure measure, Viewport quantum)
    : SimWindow(viewport, measure, TextBackend::Deterministic, quantum) {}

SimWindow::~SimWindow() = default;

void SimWindow::mount_view_hir(const ViewHirUnit& unit, HirHostBindings host) {
    const auto start = std::chrono::steady_clock::now();
    auto& s = *state_;
    require(!s.dispatching && !s.updating_frame && s.layout.root() == kNoNode,
            "mount_view_hir requires an empty SimWindow");
    require(unit.schema == kViewHirSchema && !unit.templates.empty(), "invalid HIR entry view");
    auto previous_host = std::exchange(s.host, std::move(host));
    std::vector<State::PlannedNode> plans;
    try {
        auto owned = std::make_shared<ViewHirUnit>(unit);
        plans = s.plan_template(owned, owned->templates.front(), {}, 1);
    } catch (...) {
        s.host = std::move(previous_host);
        throw;
    }
    NodeId parent = kNoNode;
    if (plans.size() > 1) {
        NodeSpec wrapper;
        wrapper.role = Role::Group;
        parent = s.layout.create_node(kNoNode, std::move(wrapper));
        s.runtime[parent].hir = true;
    }
    (void)s.mount_nodes(parent, kNoNode, std::move(plans));
    (void)s.finish_frame(*this, start);
}

NodeId SimWindow::create_node(NodeId parent, NodeSpec spec, NodeId before) {
    const auto it = state_->runtime.find(parent);
    require(it == state_->runtime.end() || !it->second.hir, "HIR owns its child order");
    return state_->layout.create_node(parent, std::move(spec), before);
}

void SimWindow::refresh_hir_children(NodeId parent, uint32_t slot) {
    auto& s = *state_;
    const auto& groups = s.runtime.at(parent).groups;
    for (size_t i = 0; i < groups.size(); ++i) {
        if (groups[i].kind == ChildKind::Each && groups[i].slot == slot) {
            if (auto plan = s.plan_sync_group(groups[i])) {
                s.apply_sync_group(parent, i, std::move(*plan));
                s.flush_input_events(*this);
            }
            return;
        }
    }
    throw std::invalid_argument("unknown HIR Each slot");
}

void SimWindow::detach_nodes(std::span<const NodeId> roots) {
    if (roots.empty()) return;
    auto& s = *state_;
    for (const auto id : roots) {
        const auto parent = s.layout.node(id).parent;
        const auto it = s.runtime.find(parent);
        require(it == s.runtime.end() || !it->second.hir, "HIR owns its child order");
    }

    // Reserve mount operations and snapshot blur before changing either subtree.
    s.layout.reserve_node_removals(roots.size());
    s.invalidate_input_focus(roots);
    for (const auto id : roots) {
        s.forget(id);
        s.layout.remove_node(id);
    }
    s.clear_capture_if_inactive();
}

void SimWindow::flush_input_events() { state_->flush_input_events(*this); }

void SimWindow::remove_node(NodeId id) {
    detach_nodes({&id, 1});
    flush_input_events();
}

void SimWindow::reorder_children(NodeId parent, std::span<const NodeId> order) {
    const auto it = state_->runtime.find(parent);
    require(it == state_->runtime.end() || !it->second.hir, "HIR owns its child order");
    state_->layout.reorder_children(parent, order);
}

void SimWindow::set_style(NodeId id, Style style) { state_->layout.set_style(id, style); }

void SimWindow::set_text(NodeId id, std::string_view text) {
    state_->layout.set_text(id, text);
}

void SimWindow::set_name(NodeId id, std::string_view name) {
    state_->layout.set_name(id, name);
}

void SimWindow::set_property(NodeId id, PropertyId property, const Literal& value) {
    const auto* schema = property_schema(property);
    require(schema && schema->codec_id == value.codec_id, "invalid SimWindow property codec");
    if (property == PropertyId::Text) {
        set_text(id, value.text);
    } else if (property == PropertyId::Cursor) {
        set_cursor(id, cursor_style(value));
    } else {
        auto style = layout().node(id).style;
        apply_style(style, property, value);
        set_style(id, style);
    }
}

ShaderView* SimWindow::shader(NodeId id) { return state_->layout.shader(id); }

void SimWindow::resize(Viewport viewport) { state_->layout.resize(viewport); }

void SimWindow::set_environment(LayoutEnvironment environment) {
    state_->layout.set_environment(environment);
}

SignalId SimWindow::create_signal(Literal value) {
    require(value.codec_id >= Bool && value.codec_id <= EnumTag32 && value.codec_id != SignalHandle8,
            "invalid SimWindow signal codec");
    require(state_->signals.size() < UINT32_MAX, "SimWindow signal IDs exhausted");
    state_->signals.push_back({std::move(value), {}});
    return static_cast<SignalId>(state_->signals.size());
}

void SimWindow::bind_signal(NodeId id, PropertyId property, SignalId signal) {
    const auto& value = state_->signal(signal).value;
    set_property(id, property, value);
    const auto tier = property_schema(property)->dirty_tier;
    state_->subscribe(id, State::Property{property, tier, {{}, {}, {signal}}});
}

void SimWindow::set_signal(SignalId id, Literal value) {
    auto& s = *state_;
    const auto& signal = s.signal(id);
    require(signal.value.codec_id == value.codec_id, "SimWindow signal codec changed");
    if (signal.value == value) return;
    const std::vector<State::SubscriptionId> pending(signal.subscriptions.begin(), signal.subscriptions.end());
    std::vector<State::SignalUpdate> updates;
    updates.reserve(pending.size());
    std::unordered_map<NodeId, Style> styles;
    // Existing expressions and incoming subtrees see the same proposed value.
    const State::ProposedSignal proposed{id, value};
    for (auto subscription : pending) {
        const auto& binding = s.subscriptions.at(subscription);
        if (binding.property) {
            const auto& p = *binding.property;
            auto result = p.expression.unit ? s.evaluate(p.expression, &proposed) : value;
            check_property(p.id, p.tier, result);
            if (p.id == PropertyId::Text) {
                updates.push_back({subscription, std::move(result.text)});
            } else if (p.id == PropertyId::Cursor) {
                updates.push_back({subscription, cursor_style(result)});
            } else {
                auto& style = styles.try_emplace(binding.node, s.layout.node(binding.node).style).first->second;
                apply_style(style, p.id, result);
                LayoutPipeline::validate_style(style);
                updates.push_back({subscription, style});
            }
        } else {
            const auto& group = s.runtime.at(binding.node).groups[binding.group];
            if (auto plan = s.plan_sync_group(group, &proposed))
                updates.push_back({subscription, std::move(*plan)});
        }
    }

    s.signal(id).value = std::move(value);
    for (auto& update : updates) {
        // An earlier structural update may have removed this subscription.
        const auto it = s.subscriptions.find(update.subscription);
        if (it == s.subscriptions.end()) continue;
        const auto& binding = it->second;
        if (const auto* text = std::get_if<std::string>(&update.value)) {
            set_text(binding.node, *text);
        } else if (const auto* style = std::get_if<Style>(&update.value)) {
            set_style(binding.node, *style);
        } else if (const auto* cursor = std::get_if<CursorStyle>(&update.value)) {
            set_cursor(binding.node, *cursor);
        } else {
            s.apply_sync_group(binding.node, binding.group, std::move(std::get<State::GroupSyncPlan>(update.value)));
        }
    }
    s.flush_input_events(*this);
}

void SimWindow::on(NodeId id, EventKind event, EventHandler handler) {
    (void)layout().node(id);
    auto& slot = state_->runtime[id].handlers[event_index(event)];
    slot = handler ? std::make_shared<EventHandler>(std::move(handler)) : nullptr;
}

void SimWindow::set_subtree_inactive(NodeId id, bool inactive) {
    // Snapshot blur before deactivating the subtree so allocation failure leaves it active.
    if (inactive) state_->invalidate_input_focus({&id, 1});
    state_->layout.set_subtree_inactive(id, inactive);
    if (!inactive) return;
    state_->clear_capture_if_inactive();
    if (state_->text_focus != kNoNode && !is_interactive(state_->text_focus)) {
        // This may be called during an existing frame.
        const auto node = std::exchange(state_->text_focus, kNoNode);
        const auto client = state_->runtime.at(node).text_input;
        client->cancel_composition();
    }
    state_->flush_input_events(*this);
}

bool SimWindow::is_interactive(NodeId id) const {
    if (!layout().contains(id)) return false;
    for (; id != kNoNode; id = layout().node(id).parent) {
        if (layout().node(id).inactive) return false;
    }
    return true;
}

bool SimWindow::click_by_role(Role role, std::string_view name) {
    const auto start = std::chrono::steady_clock::now();
    require(!state_->dispatching && !state_->updating_frame, "nested SimWindow event");
    NodeId match = kNoNode;
    const auto search = [&](const auto& self, NodeId id) -> bool {
        const auto& n = layout().node(id);
        if (n.inactive) return true;
        if (n.role == role && n.name == name) {
            if (match != kNoNode) return false;
            match = id;
        }
        for (NodeId child = n.first_child; child != kNoNode; child = layout().node(child).next_sibling) {
            if (!self(self, child)) return false;
        }
        return true;
    };
    const auto root = layout().root();
    if (root == kNoNode || !search(search, root) || match == kNoNode) return false;
    state_->dispatch(*this, {EventKind::Click, match, {}});
    (void)state_->finish_frame(*this, start);
    return true;
}

void SimWindow::click_node(NodeId id) {
    const auto start = std::chrono::steady_clock::now();
    require(!state_->dispatching && !state_->updating_frame, "nested SimWindow event");
    if (!is_interactive(id)) return;
    state_->dispatch(*this, {EventKind::Click, id, {}});
    (void)state_->finish_frame(*this, start);
}

void SimWindow::input_text(NodeId id, std::string_view text) {
    const auto start = std::chrono::steady_clock::now();
    require(!state_->dispatching && !state_->updating_frame, "nested SimWindow event");
    if (!is_interactive(id) && layout().contains(id)) return;
    require(layout().node(id).primitive == PrimitiveKind::Input, "SimWindow input requires an Input node");
    const std::string value(text);
    set_text(id, value);
    state_->dispatch(*this, {EventKind::Input, id, value});
    (void)state_->finish_frame(*this, start);
}

void SimWindow::scroll_node(NodeId id, float dx, float dy) {
    const auto start = std::chrono::steady_clock::now();
    require(!state_->dispatching && !state_->updating_frame, "nested SimWindow event");
    if (!is_interactive(id) && layout().contains(id)) return;
    const auto& node = layout().node(id);
    require(node.primitive == PrimitiveKind::Scroll || node.primitive == PrimitiveKind::VirtualList,
            "SimWindow scroll requires a scrolling node");
    auto style = node.style;
    style.composite.scroll_x += dx;
    style.composite.scroll_y += dy;
    set_style(id, style);
    state_->dispatch(*this, {EventKind::Scroll, id, {}, dx, dy});
    (void)state_->finish_frame(*this, start);
}

void SimWindow::on_input_event(NodeId id, InputHandler handler) {
    (void)layout().node(id);
    state_->runtime[id].input_handler = handler ? std::make_shared<InputHandler>(std::move(handler)) : nullptr;
}

void SimWindow::State::flush_input_events(SimWindow& sim) {
    if (dispatching || updating_frame) return;
    while (pending_pointer_cancel || !pending_blur.empty() || input_focus != notified_input_focus) {
        if (pending_pointer_cancel) {
            const auto cancel = std::exchange(pending_pointer_cancel, std::nullopt);
            dispatch_input_route(sim, cancel->route, cancel->event);
        } else if (!pending_blur.empty()) {
            const auto route = std::exchange(pending_blur, {});
            dispatch_input_route(sim, route, FocusEvent{route.front().node, false});
        } else if (notified_input_focus != kNoNode) {
            const auto previous = std::exchange(notified_input_focus, kNoNode);
            dispatch_input(sim, previous, BuiltinEventId::Focus, FocusEvent{previous, false});
        } else {
            notified_input_focus = input_focus;
            dispatch_input(sim, notified_input_focus, BuiltinEventId::Focus,
                           FocusEvent{notified_input_focus, true});
        }
    }
}

bool SimWindow::focus_input(NodeId id) {
    if (id != kNoNode && !is_interactive(id)) return false;
    state_->input_focus = id;
    state_->flush_input_events(*this);
    return true;
}

NodeId SimWindow::hit_test(float x, float y) const {
    const auto hit = [&](const auto& self, NodeId id) -> NodeId {
        if (id == kNoNode) return kNoNode;
        const auto& node = layout().node(id);
        if (node.inactive || node.style.composite.opacity <= 0) return kNoNode;
        const auto& box = node.hitbox.rect;
        const bool inside = x >= box.x && y >= box.y && x < box.x + box.w && y < box.y + box.h;
        if (!inside && (node.primitive == PrimitiveKind::Scroll || node.primitive == PrimitiveKind::VirtualList))
            return kNoNode;
        NodeId top = kNoNode;
        uint32_t rank = 0;
        for (NodeId child = node.first_child; child != kNoNode; child = layout().node(child).next_sibling) {
            const auto child_rank = layout().node(child).hitbox.z_index;
            if (top != kNoNode && child_rank < rank) continue;
            if (const auto target = self(self, child); target != kNoNode) {
                top = target;
                rank = child_rank;
            }
        }
        if (top != kNoNode) return top;
        return inside ? id : kNoNode;
    };
    return hit(hit, layout().root());
}

void SimWindow::set_cursor(NodeId id, CursorStyle style) {
    (void)layout().node(id);
    require(style <= CursorStyle::NotAllowed, "invalid cursor style");
    auto& cursor = state_->runtime[id].cursor;
    if (cursor == style) return;
    state_->dirty_cursors.insert(id);
    cursor = style;
}

CursorStyle SimWindow::cursor_at(float x, float y) const {
    auto target = state_->pointer_capture;
    if (!is_interactive(target)) target = hit_test(x, y);
    for (; target != kNoNode; target = layout().node(target).parent) {
        if (const auto found = state_->runtime.find(target);
            found != state_->runtime.end() && found->second.cursor) return *found->second.cursor;
    }
    return CursorStyle::Auto;
}

bool SimWindow::has_pointer_capture() const {
    return state_->pointer_capture != kNoNode;
}

NodeId SimWindow::State::key_target(const SimWindow& sim, NodeId native_focus) const {
    if (sim.is_interactive(native_focus)) return native_focus;
    if (sim.is_interactive(text_focus)) return text_focus;
    if (sim.is_interactive(input_focus)) return input_focus;
    return layout.root();
}

bool SimWindow::key_event(KeyEvent event, bool text_fallback, NodeId native_focus) {
    auto& s = *state_;
    const auto start = std::chrono::steady_clock::now();
    if (event.timestamp_ms == 0) event.timestamp_ms = clock().now_ms();
    const auto target = s.key_target(*this, native_focus);
    if (s.dispatch_input(*this, target, BuiltinEventId::Key, event)) {
        (void)s.finish_frame(*this, start);
        return true;
    }
    s.flush_input_events(*this);
    if (text_fallback && !(event.mods & (Modifier::Control | Modifier::Alt | Modifier::Meta))) {
        using Kind = TextInputStep::Kind;
        const auto translate = [&](Kind kind, std::u16string_view text = {}) {
            return s.step_text_input(*this, {kind, {}, text, {}}, start);
        };
        switch (event.key) {
        case Key::Escape: if (const auto handled = translate(Kind::Escape)) return *handled; break;
        case Key::Enter: if (const auto handled = translate(Kind::Newline)) return *handled; break;
        case Key::Backspace: if (const auto handled = translate(Kind::DeleteBackward)) return *handled; break;
        case Key::Delete: if (const auto handled = translate(Kind::DeleteForward)) return *handled; break;
        default: {
            const auto scalar = static_cast<uint32_t>(event.key);
            if (scalar >= 0x20 && scalar <= 0x10ffff && !(scalar >= 0x7f && scalar <= 0x9f) &&
                !(scalar >= 0xd800 && scalar <= 0xdfff)) {
                const auto offset = scalar - 0x10000;
                const char16_t text[] = {
                    static_cast<char16_t>(scalar < 0x10000 ? scalar : 0xd800 + (offset >> 10)),
                    static_cast<char16_t>(0xdc00 + (offset & 0x3ff)),
                };
                if (const auto handled = translate(Kind::Replace, {text, scalar < 0x10000 ? 1u : 2u}))
                    return *handled;
            }
            break;
        }
        }
    }
    if (target != kNoNode) (void)s.finish_frame(*this, start);
    return false;
}

bool SimWindow::pointer_event(PointerEvent event) {
    auto& s = *state_;
    if (event.timestamp_ms == 0) event.timestamp_ms = clock().now_ms();
    // A host can detach from inside an input handler or frame update.
    // Retain the route before the active handler can deactivate or remove it.
    if (event.kind == PointerKind::Cancel && (s.dispatching || s.updating_frame)) {
        if (s.pointer_capture != kNoNode) {
            s.pending_pointer_cancel.emplace(event, s.input_route(s.pointer_capture, BuiltinEventId::Pointer));
            s.pointer_capture = kNoNode;
        }
        s.capture_button = PointerButton::None;
        return false;
    }
    require(!s.dispatching && !s.updating_frame, "nested SimWindow event");
    const auto start = std::chrono::steady_clock::now();
    using enum PointerKind;
    const auto hit = event.kind == Leave || event.kind == Cancel ? kNoNode : hit_test(event.x, event.y);
    const bool was_captured = has_pointer_capture();
    if (event.kind == Down && hit != kNoNode && !was_captured) {
        s.pointer_capture = s.input_focus = hit;
        s.capture_button = event.button;
    }
    const auto dispatch = [&](NodeId target, PointerEvent value) {
        return s.dispatch_input(*this, target, BuiltinEventId::Pointer, value);
    };
    bool handled = false;
    const auto update_hover = [&] {
        const auto previous = std::exchange(s.pointer_hover, hit);
        if (previous == hit) return;
        auto crossing = event;
        crossing.button = PointerButton::None;
        crossing.clicks = 0;
        crossing.kind = Leave;
        handled = dispatch(previous, crossing) || handled;
        crossing.kind = Enter;
        handled = dispatch(hit, crossing) || handled;
    };
    if (!was_captured && event.kind != Cancel) update_hover();
    const auto capture = s.pointer_capture;
    const bool released = event.kind == Up && s.capture_button == event.button;
    if (event.kind == Cancel || released) {
        s.pointer_capture = kNoNode;
        s.capture_button = PointerButton::None;
    }
    if (event.kind != Enter && event.kind != Leave)
        handled = dispatch(capture ? capture : hit, event) || handled;
    if (was_captured && released) update_hover();
    if (hit || capture || handled || event.kind == Leave) (void)s.finish_frame(*this, start);
    return handled;
}

bool SimWindow::wheel_event(float x, float y, WheelEvent event) {
    const auto start = std::chrono::steady_clock::now();
    const auto target = hit_test(x, y);
    const bool handled = state_->dispatch_input(*this, target, BuiltinEventId::Wheel, event);
    if (target != kNoNode) (void)state_->finish_frame(*this, start);
    return handled;
}

bool SimWindow::context_menu(float x, float y) {
    const auto start = std::chrono::steady_clock::now();
    const auto target = hit_test(x, y);
    const bool handled = state_->dispatch_input(*this, target, BuiltinEventId::ContextMenu, ContextMenuEvent{x, y});
    if (target != kNoNode) (void)state_->finish_frame(*this, start);
    return handled;
}

bool SimWindow::context_menu(NodeId native_focus) {
    const auto start = std::chrono::steady_clock::now();
    const auto target = state_->key_target(*this, native_focus);
    if (target == kNoNode) return false;
    const auto& box = layout().node(target).hitbox.rect;
    const bool handled = state_->dispatch_input(*this, target, BuiltinEventId::ContextMenu,
                                              ContextMenuEvent{box.x + box.w / 2, box.y + box.h / 2});
    (void)state_->finish_frame(*this, start);
    return handled;
}

bool SimWindow::drop_event(DropEvent event) {
    auto& s = *state_;
    require(!s.dispatching && !s.updating_frame, "nested SimWindow event");
    if (!transfer_size(event.items)) return false;
    const auto start = std::chrono::steady_clock::now();
    const auto hit = event.phase == DropPhase::Leave ? kNoNode : hit_test(event.x, event.y);
    const auto previous = std::exchange(s.drop_hover, event.phase == DropPhase::Hover ? hit : kNoNode);
    if (previous == kNoNode && hit == kNoNode) return false;
    if (previous != kNoNode && previous != hit)
        s.dispatch_input(*this, previous, BuiltinEventId::Drop,
                         DropEvent{event.x, event.y, DropPhase::Leave, {}});
    bool accepted = false;
    if (hit != kNoNode) accepted = s.dispatch_input(*this, hit, BuiltinEventId::Drop, std::move(event));
    (void)s.finish_frame(*this, start);
    return accepted;
}

Transfer SimWindow::transfer() {
    auto& clipboard = state_->clipboard;
    if (!clipboard) clipboard = std::make_shared<TransferData>();
    return {
        .write_clipboard = [clipboard](const TransferData& data) {
            if (data.empty() || !transfer_size(data)) return false;
            auto copy = data;
            clipboard->swap(copy);
            return true;
        },
        .read_clipboard = [clipboard](TransferRead complete) { complete(*clipboard); },
    };
}

void SimWindow::bind_text_input(NodeId id, std::shared_ptr<const TextInputClient> client) {
    const auto kind = layout().node(id).primitive;
    require(kind == PrimitiveKind::Canvas || kind == PrimitiveKind::View,
            "text input requires a Canvas or View");
    require(!client || client->complete(), "incomplete text input client");
    auto previous = std::exchange(state_->runtime[id].text_input, std::move(client));
    if (state_->text_focus == id && previous != state_->runtime.at(id).text_input) {
        state_->text_focus = kNoNode;
        previous->cancel_composition();
    }
}

bool SimWindow::focus_text_input(NodeId id) {
    if (id != kNoNode) {
        const auto it = state_->runtime.find(id);
        if (!is_interactive(id) || it == state_->runtime.end() || !it->second.text_input) return false;
    }
    if (state_->text_focus == id) return true;
    const auto previous = focused_text_input();
    state_->text_focus = id;
    if (previous) previous->cancel_composition();
    return true;
}

std::shared_ptr<const TextInputClient> SimWindow::focused_text_input() const {
    const auto node = state_->text_focus;
    return is_interactive(node) ? state_->runtime.at(node).text_input : nullptr;
}

bool SimWindow::step_text_input(TextInputStep step) {
    return state_->step_text_input(*this, step, std::chrono::steady_clock::now()).value_or(false);
}

// An engaged result means the translated event ran and published its frame.
std::optional<bool> SimWindow::State::step_text_input(SimWindow& sim, TextInputStep step,
                                                      std::chrono::steady_clock::time_point start) {
    using enum TextInputStep::Kind;
    if (step.replacement && step.replacement->start > step.replacement->end) return {};
    const auto selection = step.selected_in_preedit;
    if (step.kind == SetMarked && (selection.start > selection.end || selection.end > step.text.size())) {
        return {};
    }
    const auto client = sim.focused_text_input();
    const auto target = client ? text_focus : input_focus;
    if (!sim.is_interactive(target)) return {};
    const auto valid_replacement = [&] {
        return !client || !step.replacement || (step.kind != Replace && step.kind != SetMarked) ||
            (client->document_length && step.replacement->end <= client->document_length());
    };
    if (!valid_replacement()) return {};
    const bool handled = dispatch_input(sim, target, BuiltinEventId::TextInput, step);
    if (handled || !client || text_focus != target || sim.focused_text_input() != client ||
        !valid_replacement() || (step.kind == Escape && !client->composing())) {
        (void)finish_frame(sim, start);
        return handled;
    }
    (void)sim.frame([&] {
        switch (step.kind) {
        case SetMarked: client->set_marked_text(step.replacement, step.text, step.selected_in_preedit); break;
        case Replace: client->replace_text(step.replacement, step.text); break;
        case Unmark: client->unmark_text(); break;
        case Newline: client->insert_newline(); break;
        case DeleteBackward: client->delete_backward(); break;
        case DeleteForward: client->delete_forward(); break;
        case Escape: client->cancel_composition(); break;
        }
    });
    return true;
}

SimClock& SimWindow::clock() noexcept { return state_->clock; }
const SimClock& SimWindow::clock() const noexcept { return state_->clock; }

void SimWindow::attach_agent(std::string_view trusted_view_hir, std::string_view sidecar, AgentHost host) {
    require(!state_->agent, "SimWindow already has an AgentBridge");
    if (!host.inspect_accessibility) {
        host.inspect_accessibility = [this] { return accessibility_tree_json(); };
    }
    state_->agent = std::make_shared<AgentBridge>(
        trusted_view_hir, sidecar, std::move(host), state_->next_agent_generation);
}

void SimWindow::attach_agent(const ViewHirUnit& trusted_view, std::string_view sidecar, AgentHost host) {
    const auto trusted = view_backend::serialize_view_hir_json(trusted_view);
    attach_agent(trusted, sidecar, std::move(host));
}

void SimWindow::detach_agent() noexcept {
    if (state_->agent) {
        state_->next_agent_generation = std::max(
            state_->next_agent_generation, state_->agent->next_generation());
        state_->agent.reset();
    }
}

bool SimWindow::has_agent() const noexcept { return bool(state_->agent); }

AgentBridge& SimWindow::agent() {
    require(bool(state_->agent), "SimWindow has no AgentBridge");
    return *state_->agent;
}

const AgentBridge& SimWindow::agent() const {
    require(bool(state_->agent), "SimWindow has no AgentBridge");
    return *state_->agent;
}

AgentHandle SimWindow::mount_agent(AgentMount mount) {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    if (mount.preview_node && !mount.preview_rect) {
        mount.preview_rect = [this, node = *mount.preview_node]() -> std::optional<Rect> {
            if (!layout().contains(node)) return {};
            return layout().node(node).hitbox.rect;
        };
    }
    if (mount.text_target != kNoNode && mount.dispatch) {
        mount.dispatch = [this, text_target = mount.text_target, dispatch = std::move(mount.dispatch)](
                             const AgentInvocation& call, std::stop_token cancel) {
            if (call.change.source == ChangeSource::Agent && state_->text_focus == text_target) {
                const auto client = focused_text_input();
                if (client && client->composing()) {
                    return AgentDispatch{.error = "text input composition active; retry the action after it ends"};
                }
            }
            return dispatch(call, cancel);
        };
    }
    return bridge->mount(std::move(mount));
}

AgentHandle SimWindow::mount_agent(AgentMount mount, NodeId text_target) {
    mount.text_target = text_target;
    return mount_agent(std::move(mount));
}

bool SimWindow::unmount_agent(AgentHandle handle) {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    return bridge->unmount(handle);
}

std::optional<GhostPreviewOverlay> SimWindow::ghost_preview() const {
    return state_->agent ? state_->agent->ghost_preview() : std::nullopt;
}

bool SimWindow::cancel_ghost_preview() {
    const auto bridge = state_->agent;
    return bridge && bridge->cancel_ghost_preview();
}

void SimWindow::record_agent_change(AgentHandle handle, std::optional<Literal> previous,
                                    std::optional<Literal> value, ChangeMeta change) {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    bridge->record_change(handle, std::move(previous), std::move(value), change);
}

void SimWindow::record_agent_removal(AgentHandle item, AgentHandle collection, ChangeMeta change) {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    bridge->record_removal(item, collection, change);
}

std::string SimWindow::snapshot() {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    return bridge->snapshot();
}

std::string SimWindow::query(const AgentQuery& request, std::stop_token cancel) {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    return bridge->query(request, cancel);
}

std::string SimWindow::query(std::string_view request, std::stop_token cancel) {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    return bridge->query(request, cancel);
}

std::string SimWindow::act(std::string_view request, std::stop_token cancel) {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    return bridge->act(request, cancel);
}

std::string SimWindow::observe(uint64_t after_id) {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    return bridge->observe(after_id);
}

std::string SimWindow::history() {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    return bridge->history();
}

std::string SimWindow::undo_source(UndoSource source, std::stop_token cancel) {
    const auto bridge = state_->agent;
    require(bool(bridge), "SimWindow has no AgentBridge");
    return bridge->undo_source(source, cancel);
}

MountBatch SimWindow::commit() {
    require(!state_->dispatching && !state_->updating_frame, "SimWindow commits after the update returns");
    return state_->finish_frame(*this, std::chrono::steady_clock::now());
}

MountBatch SimWindow::frame(const std::function<void()>& update) {
    require(!state_->dispatching && !state_->updating_frame, "nested SimWindow frame");
    const auto start = std::chrono::steady_clock::now();
    state_->updating_frame = true;
    try {
        update();
    } catch (...) {
        state_->updating_frame = false;
        throw;
    }
    state_->updating_frame = false;
    return state_->finish_frame(*this, start);
}

double SimWindow::frame_ms() const noexcept { return state_->frame_ms; }
bool SimWindow::frame_within_budget() const noexcept { return frame_ms() <= frame_budget_ms; }

MountBatch SimWindow::last_batch() const { return layout().last_batch(); }

void SimWindow::clear_trace() noexcept {
    state_->layout.clear_trace();
    state_->last_trace = {};
    state_->frame_ms = 0;
}

const FrameTrace& SimWindow::trace() const noexcept { return state_->last_trace; }

std::string SimWindow::trace_json() const {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    write_trace(out, *this);
    auto result = out.str();
    if (!result.empty() && result.back() == '\n') result.pop_back();
    return result;
}

size_t SimWindow::last_commit_mount_ops() const noexcept { return trace().mount_ops; }
size_t SimWindow::last_commit_relayout_nodes() const noexcept { return trace().relayout_nodes; }
size_t SimWindow::last_commit_repaint_layers() const noexcept { return trace().repaint_layers; }
size_t SimWindow::last_commit_composite_ops() const noexcept { return trace().composite_ops; }
size_t SimWindow::frame_heap_allocs() const noexcept { return trace().heap_allocs; }
bool SimWindow::has_layout_overflow() const noexcept { return layout().has_layout_overflow(); }
bool SimWindow::has_overlapping_hitboxes() const noexcept { return layout().has_overlapping_hitboxes(); }
const LayoutPipeline& SimWindow::layout() const noexcept { return state_->layout; }

ShapedText SimWindow::measure_text(std::string_view text, FontToken font, float size, float width) {
    return state_->layout.measure_text(text, font, size, width);
}

void SimWindow::set_virtual_accessibility(NodeId surface, VirtualAccessibilityProvider provider) {
    state_->layout.set_virtual_accessibility(surface, std::move(provider));
}

bool SimWindow::assistive_tech_active() const noexcept {
    return layout().virtual_accessibility()->active();
}

void SimWindow::set_assistive_tech_active(bool active) {
    layout().virtual_accessibility()->set_active(active);
}

std::string SimWindow::accessibility_tree_json() const {
    const auto scene = layout().virtual_accessibility();
    scene->set_active(true);
    if (layout().root() == kNoNode) return "null";
    std::ostringstream out;
    out.imbue(std::locale::classic());
    if (is_interactive(layout().root())) accessibility_json(out, *this, layout().root(), scene.get());
    else out << "null";
    return out.str();
}

void write_trace(std::ostream& out, const SimWindow& sim) {
    constexpr std::string_view op_names[] = {
        "CreateNode", "RemoveNode", "MoveNode", "SetComposite", "SetPaint", "SetBounds",
        "SetText", "SetRepaintLayer", "SetName",
    };
    const auto batch = sim.last_batch();
    const auto precision = out.precision();
    out << "{\"mount_ops\":" << sim.last_commit_mount_ops()
        << ",\"frame_ms\":" << std::setprecision(10) << sim.frame_ms()
        << std::setprecision(static_cast<int>(precision))
        << ",\"frame_budget_ms\":" << SimWindow::frame_budget_ms
        << ",\"frame_within_budget\":" << (sim.frame_within_budget() ? "true" : "false")
        << ",\"relayout_nodes\":" << sim.last_commit_relayout_nodes()
        << ",\"repaint_layers\":" << sim.last_commit_repaint_layers()
        << ",\"composite_ops\":" << sim.last_commit_composite_ops()
        << ",\"heap_allocs\":" << sim.frame_heap_allocs()
        << ",\"has_layout_overflow\":" << (sim.has_layout_overflow() ? "true" : "false")
        << ",\"has_overlapping_hitboxes\":" << (sim.has_overlapping_hitboxes() ? "true" : "false")
        << ",\"ops\":[";
    for (uint32_t i = 0; i < batch.size(); ++i) {
        const auto op = batch.op(i);
        if (i != 0) out << ',';
        out << "{\"op\":";
        json_string(out, op_names[op.opcode]);
        out << ",\"node_id\":" << op.node_id;
        if (op.opcode == KOVAR_MOUNT_CREATE_NODE) {
            out << ",\"parent\":" << op.payload.create.placement.parent
                << ",\"before\":" << op.payload.create.placement.before
                << ",\"slot\":" << op.payload.create.structural_slot_id;
        } else if (op.opcode == KOVAR_MOUNT_MOVE_NODE) {
            out << ",\"parent\":" << op.payload.move.parent << ",\"before\":" << op.payload.move.before;
        } else if (op.opcode == KOVAR_MOUNT_SET_TEXT) {
            out << ",\"text\":";
            json_string(out, batch.string(op.payload.text.text));
        } else if (op.opcode == KOVAR_MOUNT_SET_NAME) {
            out << ",\"name\":";
            json_string(out, batch.string(op.payload.name));
        }
        out << '}';
    }
    out << "],\"accessibility\":";
    const auto root = sim.layout().root();
    if (root && sim.is_interactive(root)) accessibility_json(out, sim, root);
    else out << "null";
    out << "}\n";
}

} // namespace kovar::ui

namespace {
struct TransferTicket {
    int64_t status = -1; // -1 pending, -2 failed, otherwise the encoded length.
    kovar::ui::TransferBytes bytes;
};
using SharedTransferTicket = std::shared_ptr<TransferTicket>;
} // namespace

extern "C" uintptr_t kovar_transfer_write(const kovar::ui::Transfer* endpoint,
                                          const uint8_t* data, size_t size) noexcept {
    if (!endpoint || !endpoint->write_clipboard || !data) return 0;
    try {
        auto decoded = kovar::ui::decode_transfer({data, size});
        if (!decoded || decoded->empty()) return 0;
        auto ticket = std::make_unique<SharedTransferTicket>(std::make_shared<TransferTicket>());
        (*ticket)->status = endpoint->write_clipboard(*decoded) ? 0 : -2;
        return reinterpret_cast<uintptr_t>(ticket.release());
    } catch (...) { return 0; }
}

extern "C" uintptr_t kovar_transfer_read(const kovar::ui::Transfer* endpoint) noexcept {
    if (!endpoint || !endpoint->read_clipboard) return 0;
    try {
        auto ticket = std::make_unique<SharedTransferTicket>(std::make_shared<TransferTicket>());
        endpoint->read_clipboard([weak = std::weak_ptr<TransferTicket>(*ticket)](auto data) {
            const auto live = weak.lock();
            if (!live || live->status != -1) return;
            live->status = -2;
            if (data) {
                try {
                    if (auto bytes = kovar::ui::encode_transfer(*data)) {
                        live->bytes = std::move(*bytes);
                        live->status = static_cast<int64_t>(live->bytes.size());
                    }
                } catch (...) {}
            }
        });
        return reinterpret_cast<uintptr_t>(ticket.release());
    } catch (...) { return 0; }
}

extern "C" int64_t kovar_transfer_poll(uintptr_t ticket) noexcept {
    return ticket ? (*reinterpret_cast<SharedTransferTicket*>(ticket))->status : -2;
}

extern "C" int32_t kovar_transfer_copy(uintptr_t ticket, uint8_t* out, size_t size) noexcept {
    if (!ticket || !out) return 0;
    const auto& request = **reinterpret_cast<SharedTransferTicket*>(ticket);
    if (request.status < 0 || size != request.bytes.size()) return 0;
    std::ranges::copy(request.bytes, out);
    return 1;
}

extern "C" void kovar_transfer_destroy(uintptr_t ticket) noexcept {
    delete reinterpret_cast<SharedTransferTicket*>(ticket);
}
