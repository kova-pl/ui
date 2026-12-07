#include "kova/ui/accessibility_json.hpp"
#include "kova/ui/sim_window.hpp"

#include <algorithm>
#include <charconv>
#include <bit>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <deque>
#include <map>
#include <new>
#include <stdexcept>
#include <ostream>
#include <sstream>
#include <set>
#include <unordered_map>
#include <utility>
#include <variant>

namespace kova::ui {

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

bool is_pure_style_or_cursor_prop(PropertyId prop) noexcept {
    switch (prop) {
    case PropertyId::Text:
    case PropertyId::AccessibilityRole:
    case PropertyId::HeadingLevel:
    case PropertyId::RoleDescription:
    case PropertyId::VirtualAccessibility:
    case PropertyId::ShaderSource:
    case PropertyId::ShaderUniforms:
        return false;
    default:
        return true;
    }
}

bool try_apply_paint_or_composite(Paint& paint, Composite& composite, PropertyId property, const Literal& v) {
    using enum PropertyId;
    const auto u = low(v);
    const float f = std::bit_cast<float>(u);
    switch (property) {
    case Transform: composite = parse_transform(v.text, composite); return true;
    case Opacity: composite.opacity = f; return true;
    case ScrollX: composite.scroll_x = f; return true;
    case ScrollY: composite.scroll_y = f; return true;
    case Bg: paint.bg = u; return true;
    case Color: paint.color = u; return true;
    case BorderColor: paint.border_color = u; return true;
    case Shadow: paint.shadow = u; return true;
    case Radius: paint.radius = f; return true;
    case Backdrop: paint.backdrop = u; return true;
    case Src: case Placeholder: return true;
    default: return false;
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

    template<class Id, class T>
    class PagedTable {
    public:
        static constexpr size_t kPageBits = 8;
        static constexpr size_t kPageSize = size_t{1} << kPageBits;
        static constexpr size_t kPageMask = kPageSize - 1;

        T* find_ptr(Id id) noexcept {
            const size_t page_idx = static_cast<size_t>(id) >> kPageBits;
            if (page_idx >= pages_.size()) return nullptr;
            auto* page = pages_[page_idx].get();
            if (!page) return nullptr;
            auto& slot = page->slots[static_cast<size_t>(id) & kPageMask];
            return slot.occupied ? slot.ptr() : nullptr;
        }
        const T* find_ptr(Id id) const noexcept {
            const size_t page_idx = static_cast<size_t>(id) >> kPageBits;
            if (page_idx >= pages_.size()) return nullptr;
            const auto* page = pages_[page_idx].get();
            if (!page) return nullptr;
            const auto& slot = page->slots[static_cast<size_t>(id) & kPageMask];
            return slot.occupied ? slot.ptr() : nullptr;
        }
        T& at(Id id) {
            if (auto* p = find_ptr(id)) return *p;
            throw std::out_of_range("unknown SimWindow table entry");
        }
        const T& at(Id id) const {
            if (const auto* p = find_ptr(id)) return *p;
            throw std::out_of_range("unknown SimWindow table entry");
        }
        void reserve_for_count(size_t max_id) {
            const size_t pages_needed = (max_id + kPageSize) >> kPageBits;
            if (pages_needed > pages_.capacity()) pages_.reserve(pages_needed);
        }
        T& operator[](Id id) {
            return ensure_slot(id);
        }
        template<class... Args>
        T& emplace_at(Id id, Args&&... args) {
            const size_t page_idx = static_cast<size_t>(id) >> kPageBits;
            if (page_idx >= pages_.size()) pages_.resize(page_idx + 1);
            auto& page = pages_[page_idx];
            if (!page) page = free_page_ ? std::move(free_page_) : std::make_unique<Page>();
            auto& slot = page->slots[static_cast<size_t>(id) & kPageMask];
            if (slot.occupied) {
                std::destroy_at(slot.ptr());
            } else {
                slot.occupied = true;
                ++page->live;
            }
            std::construct_at(slot.ptr(), std::forward<Args>(args)...);
            return *slot.ptr();
        }
        void erase(Id id) noexcept {
            const size_t page_idx = static_cast<size_t>(id) >> kPageBits;
            if (page_idx >= pages_.size()) return;
            auto& page = pages_[page_idx];
            if (!page) return;
            auto& slot = page->slots[static_cast<size_t>(id) & kPageMask];
            if (!slot.occupied) return;
            std::destroy_at(slot.ptr());
            slot.occupied = false;
            if (--page->live == 0) free_page_ = std::move(page);
        }

    private:
        T& ensure_slot(Id id) {
            const size_t page_idx = static_cast<size_t>(id) >> kPageBits;
            if (page_idx >= pages_.size()) pages_.resize(page_idx + 1);
            auto& page = pages_[page_idx];
            if (!page) page = free_page_ ? std::move(free_page_) : std::make_unique<Page>();
            auto& slot = page->slots[static_cast<size_t>(id) & kPageMask];
            if (!slot.occupied) {
                std::construct_at(slot.ptr());
                slot.occupied = true;
                ++page->live;
            }
            return *slot.ptr();
        }
        struct Slot {
            bool occupied = false;
            alignas(T) unsigned char storage[sizeof(T)];
            T* ptr() noexcept { return std::launder(reinterpret_cast<T*>(storage)); }
            const T* ptr() const noexcept { return std::launder(reinterpret_cast<const T*>(storage)); }
        };
        struct Page {
            uint32_t live = 0;
            std::array<Slot, kPageSize> slots;
            Page() noexcept {}
            ~Page() {
                if (live == 0) return;
                for (auto& s : slots) {
                    if (s.occupied) {
                        std::destroy_at(s.ptr());
                        s.occupied = false;
                    }
                }
            }
        };
        std::vector<std::unique_ptr<Page>> pages_;
        std::unique_ptr<Page> free_page_;
    };

    struct Signal {
        Literal value;
        std::vector<SubscriptionId> subscriptions;
    };
    struct ProposedSignal {
        SignalId id;
        const Literal& value;
    };
    struct InternedPureExpr {
        std::vector<ExprInstruction> code;
        std::vector<SignalId> dependencies;
    };
    struct PureMemo {
        uint64_t epoch = 0;
        Literal value;
        TextFingerprint fingerprint{};
        bool has_fingerprint = false;
    };
    struct Expression {
        const ViewHirUnit* unit = nullptr;
        uint32_t pure_id = 0;
        std::span<const ExprInstruction> pure_code{};
        std::span<const SignalId> pure_deps{};
        std::vector<ExprInstruction> owned_code;
        std::vector<SignalId> owned_deps;

        std::span<const ExprInstruction> instructions() const noexcept {
            return pure_id ? pure_code : std::span<const ExprInstruction>(owned_code);
        }
        std::span<const SignalId> dependencies() const noexcept {
            return pure_id ? pure_deps : std::span<const SignalId>(owned_deps);
        }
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
    };
    struct CompiledStyleConstant {
        StyleArchetypePtr archetype;
        std::optional<CursorStyle> cursor;
        bool pure_style = false;
    };
    struct CompiledTemplateMeta {
        std::vector<uint32_t> root_indices;
        bool has_cycle = false;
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
        StyleArchetypePtr archetype;
        std::unique_ptr<Style> custom_style;
        Paint paint{};
        Composite composite{1, 0, 0, 1, 0, 0, 1, 0, 0};
        std::string name;
        std::string text;
        std::string role_description;
        VirtualAccessibilityProvider virtual_accessibility;
        std::optional<CursorStyle> cursor;
        std::unique_ptr<ShaderView> shader;
        std::vector<Property> properties;
        std::vector<std::pair<uint32_t, CallbackImport>> events;
        std::vector<PlannedNode> direct_children;
        std::vector<PlannedGroup> groups;
        uint32_t structural_slot_id = 0;
        PrimitiveKind primitive = PrimitiveKind::View;
        Role role = Role::None;
        uint8_t heading_level = 0;
        uint8_t boundary_flags = 0;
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
    struct OwnedTextPayload {
        std::string text;
        TextFingerprint fingerprint{};
    };
    struct SignalUpdate {
        enum class Kind : uint8_t { PaintProp, TextMemo, TextOwned, Cursor, StyleProp, GroupSync };
        SubscriptionId subscription = 0;
        uint32_t payload = 0;
        PropertyId prop_id = PropertyId::Bg;
        Kind kind = Kind::PaintProp;
        CursorStyle cursor = CursorStyle::Auto;
    };
    static_assert(std::is_trivially_destructible_v<SignalUpdate>);
    struct SignalUpdatePayloads {
        std::vector<OwnedTextPayload> texts;
        std::vector<Literal> literals;
        std::vector<GroupSyncPlan> plans;
        void clear() noexcept {
            texts.clear();
            literals.clear();
            plans.clear();
        }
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
    PagedTable<NodeId, NodeState> runtime;
    std::vector<Signal> signals;
    PagedTable<SubscriptionId, Subscription> subscriptions;
    SubscriptionId next_subscription = 1;
    bool dispatching = false;
    std::vector<Unit> retained_units;
    std::unordered_map<const ViewHirUnit*, std::vector<std::optional<CompiledStyleConstant>>> unit_styles;
    std::unordered_map<const ViewTemplate*, CompiledTemplateMeta> template_metas;
    std::vector<bool> referenced_scratch;
    std::vector<uint32_t> slots_scratch;
    std::deque<InternedPureExpr> pure_exprs;
    std::vector<PureMemo> pure_memos;
    std::unordered_map<uint64_t, std::vector<uint32_t>> pure_index;
    std::vector<ExprInstruction> compile_scratch;
    std::vector<SignalId> dep_scratch;
    std::vector<ui::Literal> eval_stack;
    bool evaluating = false;
    uint64_t eval_epoch = 1;
    std::vector<SubscriptionId> pending_scratch;
    std::vector<SignalUpdate> updates_scratch;
    SignalUpdatePayloads payloads_scratch;
    bool setting_signal = false;

    const ViewHirUnit* retain_unit(const Unit& u) {
        if (!u) return nullptr;
        for (const auto& existing : retained_units) {
            if (existing.get() == u.get()) return existing.get();
        }
        retained_units.push_back(u);
        return u.get();
    }

    Signal& signal(SignalId id) {
        require(id != 0 && id <= signals.size(), "unknown SimWindow signal");
        return signals[id - 1];
    }

    Expression expression(const ViewHirUnit* unit, const std::vector<ExprInstruction>& code);
    Literal evaluate(const Expression& e, const ProposedSignal* proposed);
    std::vector<uint64_t> keys(const Group& group, const ProposedSignal* proposed);
    const CompiledStyleConstant& compile_style_constant(const ViewHirUnit* unit, uint32_t style_idx);
    const CompiledTemplateMeta& compile_template_meta(const ViewTemplate& view);
    std::vector<PlannedNode> plan_template(const ViewHirUnit* unit, const ViewTemplate& view,
                                           const std::vector<uint64_t>& path, uint32_t depth,
                                           const ProposedSignal* proposed = nullptr);
    std::vector<PlannedNode> plan_instance(const Group& group, uint64_t key, const ProposedSignal* proposed);
    PlannedNode plan_node(const ViewHirUnit* unit, const ViewTemplate& view, uint32_t index,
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

SimWindow::State::Expression SimWindow::State::expression(const ViewHirUnit* unit, const std::vector<ExprInstruction>& code) {
    Expression e;
    e.unit = unit;
    if (code.empty()) return e;
    compile_scratch.assign(code.begin(), code.end());
    dep_scratch.clear();
    bool is_pure = true;
    for (auto& instruction : compile_scratch) {
        if (instruction.op == ExprOp::ReadSignal) {
            const auto& field = unit->field_imports.at(instruction.import_idx);
            require(field.codec_id == SignalHandle8 && bool(host.resolve_signal), "unbound HIR signal import");
            const auto id = host.resolve_signal(field);
            (void)signal(id);
            if (std::find(dep_scratch.begin(), dep_scratch.end(), id) == dep_scratch.end()) {
                dep_scratch.push_back(id);
            }
            instruction.import_idx = id;
        } else if (instruction.op == ExprOp::ReadField || instruction.op == ExprOp::DispatchThunk) {
            is_pure = false;
        }
    }
    if (is_pure) {
        uint64_t h = 14695981039346656037ull;
        const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
        mix(compile_scratch.size());
        for (const auto& ins : compile_scratch) {
            mix(static_cast<uint64_t>(ins.op));
            mix(ins.import_idx);
            mix(static_cast<uint64_t>(ins.value.codec_id));
            mix(ins.value.bits);
            for (unsigned char c : ins.value.text) mix(c);
        }
        auto& bucket = pure_index[h];
        for (uint32_t pid : bucket) {
            const auto& existing = pure_exprs[pid - 1];
            if (existing.code == compile_scratch) {
                e.pure_id = pid;
                e.pure_code = existing.code;
                e.pure_deps = existing.dependencies;
                return e;
            }
        }
        pure_exprs.push_back({compile_scratch, dep_scratch});
        pure_memos.push_back({});
        const uint32_t pid = static_cast<uint32_t>(pure_exprs.size());
        bucket.push_back(pid);
        const auto& stored = pure_exprs.back();
        e.pure_id = pid;
        e.pure_code = stored.code;
        e.pure_deps = stored.dependencies;
        return e;
    }
    e.owned_code = compile_scratch;
    e.owned_deps = dep_scratch;
    return e;
}

Literal SimWindow::State::evaluate(const Expression& e, const ProposedSignal* proposed) {
    if (e.pure_id != 0) {
        auto& memo = pure_memos[e.pure_id - 1];
        if (memo.epoch == eval_epoch) return memo.value;
    }
    using enum ExprOp;
    std::vector<ui::Literal> reentrant_stack;
    const bool use_member = !evaluating;
    auto& stack = use_member ? eval_stack : reentrant_stack;
    struct EvalGuard {
        bool& flag;
        bool active;
        ~EvalGuard() { if (active) flag = false; }
    } guard{evaluating, use_member};
    if (use_member) evaluating = true;
    stack.clear();
    const auto code = e.instructions();
    if (stack.capacity() < code.size()) stack.reserve(code.size());
    for (const auto& op : code) {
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
    auto out = std::move(stack.back());
    if (e.pure_id != 0) {
        auto& memo = pure_memos[e.pure_id - 1];
        memo.value = out;
        memo.has_fingerprint = false;
        memo.epoch = eval_epoch;
    }
    return out;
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
    std::vector<uint64_t> sorted_keys = order;
    std::sort(sorted_keys.begin(), sorted_keys.end());
    require(std::adjacent_find(sorted_keys.begin(), sorted_keys.end()) == sorted_keys.end(), "duplicate HIR Each key");
    return order;
}

const SimWindow::State::CompiledStyleConstant& SimWindow::State::compile_style_constant(
    const ViewHirUnit* unit, uint32_t style_idx) {
    const auto& sc = unit->style_constants.at(style_idx);
    auto& vec = unit_styles[unit];
    if (vec.size() < unit->style_constants.size()) vec.resize(unit->style_constants.size());
    if (vec[style_idx]) return *vec[style_idx];

    CompiledStyleConstant compiled;
    bool pure = true;
    for (const auto& p : sc.props) {
        if (!is_pure_style_or_cursor_prop(p.property_id)) {
            pure = false;
            break;
        }
    }
    if (pure) {
        Style base;
        for (const auto& p : sc.props) {
            check_property(p.property_id, p.dirty_tier, p.value);
            if (p.property_id == PropertyId::Cursor) compiled.cursor = cursor_style(p.value);
            else apply_style(base, p.property_id, p.value);
        }
        compiled.archetype = StyleArchetype::create(std::move(base));
        compiled.pure_style = true;
    }
    vec[style_idx] = std::move(compiled);
    return *vec[style_idx];
}

const SimWindow::State::CompiledTemplateMeta& SimWindow::State::compile_template_meta(const ViewTemplate& view) {
    auto it = template_metas.find(&view);
    if (it != template_metas.end()) return it->second;

    referenced_scratch.assign(view.nodes.size(), false);
    slots_scratch.clear();
    slots_scratch.reserve(view.nodes.size() * 2);
    size_t edges = 0;
    for (const auto& n : view.nodes) {
        slots_scratch.push_back(n.structural_slot_id);
        for (const auto& child : n.children) {
            if (child.kind != ChildKind::Node) {
                slots_scratch.push_back(child.structural_slot_id);
                continue;
            }
            require(child.index < referenced_scratch.size() && !referenced_scratch[child.index],
                    "invalid HIR node graph");
            referenced_scratch[child.index] = true;
            ++edges;
        }
    }
    std::sort(slots_scratch.begin(), slots_scratch.end());
    require(std::adjacent_find(slots_scratch.begin(), slots_scratch.end()) == slots_scratch.end(),
            "duplicate HIR structural slot");

    CompiledTemplateMeta meta;
    for (uint32_t i = 0; i < view.nodes.size(); ++i) {
        if (!referenced_scratch[i]) meta.root_indices.push_back(i);
    }
    size_t visited_edges = 0;
    const auto walk = [&](const auto& self, uint32_t idx) -> void {
        for (const auto& child : view.nodes[idx].children) {
            if (child.kind != ChildKind::Node) continue;
            ++visited_edges;
            self(self, child.index);
        }
    };
    for (uint32_t r : meta.root_indices) walk(walk, r);
    meta.has_cycle = (edges != visited_edges);
    return template_metas.emplace(&view, std::move(meta)).first->second;
}

std::vector<SimWindow::State::PlannedNode> SimWindow::State::plan_template(
    const ViewHirUnit* unit, const ViewTemplate& view, const std::vector<uint64_t>& path, uint32_t depth,
    const ProposedSignal* proposed) {
    const auto& meta = compile_template_meta(view);
    std::vector<PlannedNode> roots;
    roots.reserve(meta.root_indices.size());
    for (uint32_t i : meta.root_indices) {
        roots.push_back(plan_node(unit, view, i, path, depth, proposed));
    }
    require(!meta.has_cycle, "cycle in HIR node graph");
    return roots;
}

std::vector<SimWindow::State::PlannedNode> SimWindow::State::plan_instance(
    const Group& g, uint64_t key, const ProposedSignal* proposed) {
    const ViewHirUnit* unit = g.expression.unit;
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
        unit = retain_unit(std::make_shared<ViewHirUnit>(*child));
        target = unit->templates.front().template_id;
    }
    const auto view = std::find_if(unit->templates.begin(), unit->templates.end(),
                                   [=](const ViewTemplate& t) { return t.template_id == target; });
    require(view != unit->templates.end(), "unknown HIR child template");
    return plan_template(unit, *view, path, g.depth, proposed);
}

SimWindow::State::PlannedNode SimWindow::State::plan_node(
    const ViewHirUnit* unit, const ViewTemplate& view, uint32_t index, const std::vector<uint64_t>& path, uint32_t depth,
    const ProposedSignal* proposed) {
    require(depth <= kMaxViewDepth, "HIR exceeds maximum view depth");
    const auto& n = view.nodes.at(index);
    require(n.primitive <= PrimitiveKind::Overlay, "unknown HIR primitive");
    PlannedNode plan;
    plan.primitive = n.primitive;
    plan.structural_slot_id = n.structural_slot_id;
    plan.boundary_flags = n.boundary_flags;
    if (host.accessibility) {
        auto a = host.accessibility({unit->view_id, view.template_id, n.structural_slot_id, path});
        plan.role = a.role;
        plan.heading_level = a.metadata.heading_level.value_or(0);
        validate_accessibility(plan.role, a.metadata.heading_level);
        plan.role_description = std::move(a.metadata.role_description);
        plan.virtual_accessibility = std::move(a.virtual_accessibility);
        plan.name = std::move(a.name);
    }
    bool paint_or_composite_mutated = false;
    const auto apply = [&](const PropertyWrite& p) {
        check_property(p.property_id, p.dirty_tier, p.value);
        switch (p.property_id) {
        case PropertyId::Cursor: plan.cursor = cursor_style(p.value); return;
        case PropertyId::Text: plan.text = p.value.text; return;
        case PropertyId::AccessibilityRole:
            require(p.value.bits <= static_cast<uint8_t>(Role::Paragraph), "invalid HIR accessibility role");
            plan.role = static_cast<Role>(p.value.bits);
            return;
        case PropertyId::HeadingLevel:
            require(p.value.bits >= 1 && p.value.bits <= 6, "invalid HIR heading level");
            plan.heading_level = static_cast<uint8_t>(p.value.bits);
            return;
        case PropertyId::RoleDescription: plan.role_description = p.value.text; return;
        case PropertyId::VirtualAccessibility:
            require(p.value.bits == 1 && plan.virtual_accessibility &&
                    (plan.primitive == PrimitiveKind::Canvas || plan.primitive == PrimitiveKind::View),
                    "unbound HIR virtual accessibility provider");
            return;
        default: break;
        }
        if (try_apply_paint_or_composite(plan.paint, plan.composite, p.property_id, p.value)) {
            paint_or_composite_mutated = true;
            return;
        }
        if (!plan.custom_style) {
            plan.custom_style = std::make_unique<Style>(plan.archetype ? plan.archetype->style() : Style{});
            plan.archetype.reset();
        }
        apply_style(*plan.custom_style, p.property_id, p.value);
    };
    if (n.style_idx != kNoIndex) {
        const auto& cs = compile_style_constant(unit, n.style_idx);
        if (cs.pure_style) {
            plan.archetype = cs.archetype;
            plan.paint = cs.archetype->style().paint;
            plan.composite = cs.archetype->style().composite;
            if (cs.cursor) plan.cursor = cs.cursor;
        } else {
            for (const auto& p : unit->style_constants[n.style_idx].props) apply(p);
        }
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
        if (!e.dependencies().empty()) plan.properties.push_back({rx.property_id, rx.dirty_tier, std::move(e)});
    }
    if (plan.custom_style) {
        plan.custom_style->paint = plan.paint;
        plan.custom_style->composite = plan.composite;
        LayoutPipeline::validate_style(*plan.custom_style);
    } else if (paint_or_composite_mutated) {
        const float nums[] = {plan.composite.a, plan.composite.b, plan.composite.c, plan.composite.d,
                              plan.composite.tx, plan.composite.ty, plan.composite.opacity,
                              plan.composite.scroll_x, plan.composite.scroll_y, plan.paint.radius};
        if (!std::all_of(std::begin(nums), std::end(nums), [](float v) { return std::isfinite(v); }))
            throw std::invalid_argument("invalid UI style");
    }
    validate_accessibility(plan.role, plan.heading_level ? std::optional<uint8_t>(plan.heading_level) : std::nullopt);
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
    const bool all_static_nodes = !n.children.empty() &&
        std::ranges::all_of(n.children, [](const ChildBinding& c) {
            return c.kind == ChildKind::Node && c.expression.empty();
        });
    if (all_static_nodes) {
        plan.direct_children.reserve(n.children.size());
        for (const auto& child : n.children) {
            plan.direct_children.push_back(plan_node(unit, view, child.index, path, depth + 1, proposed));
        }
    } else {
        plan.groups.reserve(n.children.size());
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
    }
    return plan;
}

void SimWindow::State::subscribe(NodeId id, std::optional<Property> property, size_t group) {
    auto& node = runtime[id];
    const auto subscription = next_subscription++;
    const auto& s = subscriptions.emplace_at(subscription, Subscription{id, std::move(property), group});
    const auto& e = s.property ? s.property->expression : node.groups[group].expression;
    for (auto dependency : e.dependencies()) {
        auto& subs = signal(dependency).subscriptions;
        if (subs.empty() || subs.back() < subscription) {
            subs.push_back(subscription);
        } else {
            auto pos = std::lower_bound(subs.begin(), subs.end(), subscription);
            if (pos == subs.end() || *pos != subscription) subs.insert(pos, subscription);
        }
    }
    node.subscriptions.push_back(subscription);
}

std::vector<NodeId> SimWindow::State::mount_nodes(
    NodeId parent, NodeId before, std::vector<PlannedNode> plans) {
    const auto mount_one = [&](const auto& self, NodeId p_id, NodeId bef, PlannedNode& plan) -> NodeId {
        const NodeId id = layout.create_hir_node(
            p_id, bef, plan.primitive, plan.role, plan.heading_level, plan.structural_slot_id,
            plan.boundary_flags, plan.archetype, std::move(plan.custom_style), plan.paint,
            plan.composite, std::move(plan.name), std::move(plan.text),
            std::move(plan.role_description), std::move(plan.virtual_accessibility));
        if (plan.shader) layout.set_shader(id, std::move(plan.shader));
        const bool needs_runtime = plan.cursor.has_value() || !plan.events.empty() ||
                                   !plan.properties.empty() || !plan.groups.empty();
        if (needs_runtime) {
            auto& state = runtime[id];
            state.cursor = plan.cursor;
            state.events = std::move(plan.events);
            if (!plan.properties.empty()) {
                state.subscriptions.reserve(plan.properties.size());
                for (auto& property : plan.properties) subscribe(id, std::move(property));
            }
        }
        for (auto& direct : plan.direct_children) {
            (void)self(self, id, kNoNode, direct);
        }
        if (!plan.groups.empty()) {
            auto& state = runtime[id];
            state.groups.reserve(plan.groups.size());
            for (auto& child : plan.groups) {
                auto& group = state.groups.emplace_back(std::move(child.group));
                group.roots.reserve(child.instances.size());
                for (auto& instance : child.instances) {
                    std::vector<NodeId> inst_roots;
                    inst_roots.reserve(instance.size());
                    for (auto& item : instance) inst_roots.push_back(self(self, id, kNoNode, item));
                    group.roots.push_back(std::move(inst_roots));
                }
                if (!group.expression.dependencies().empty()) subscribe(id, {}, state.groups.size() - 1);
            }
        }
        return id;
    };
    std::vector<NodeId> roots;
    roots.reserve(plans.size());
    for (auto& plan : plans) roots.push_back(mount_one(mount_one, parent, before, plan));
    return roots;
}

void SimWindow::State::forget(NodeId id) {
    for (NodeId child = layout.get(id).first_child; child != kNoNode; child = layout.get(child).next_sibling) {
        forget(child);
    }
    dirty_cursors.erase(id);
    if (text_focus == id) text_focus = kNoNode;
    auto* node_ptr = runtime.find_ptr(id);
    if (!node_ptr) return;
    for (auto subscription : node_ptr->subscriptions) {
        const auto& s = subscriptions.at(subscription);
        const auto& e = s.property ? s.property->expression : node_ptr->groups[s.group].expression;
        for (auto dependency : e.dependencies()) {
            auto& subs = signal(dependency).subscriptions;
            auto pos = std::lower_bound(subs.begin(), subs.end(), subscription);
            if (pos != subs.end() && *pos == subscription) subs.erase(pos);
        }
        subscriptions.erase(subscription);
    }
    runtime.erase(id);
}

void SimWindow::State::clear_capture_if_inactive() {
    if (pointer_capture == kNoNode) return;
    NodeId id = pointer_capture;
    if (!layout.contains(id)) {
        pointer_capture = kNoNode;
        capture_button = PointerButton::None;
        return;
    }
    for (; id != kNoNode; id = layout.get(id).parent) {
        if (!layout.get(id).inactive) continue;
        pointer_capture = kNoNode;
        capture_button = PointerButton::None;
        return;
    }
}

void SimWindow::State::invalidate_input_focus(std::span<const NodeId> subtrees) {
    const auto contains = [&](NodeId id) {
        for (; id != kNoNode; id = layout.get(id).parent) {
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
    for (NodeId id = layout.get(parent).first_child; id != kNoNode; id = layout.get(id).next_sibling) {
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
    const auto* node_ptr = runtime.find_ptr(event.node_id);
    if (!node_ptr) return;
    const auto index = event_index(event.kind);
    const auto handler = node_ptr->handlers[index];
    std::optional<CallbackImport> import;
    if (host.event_ids[index]) {
        const auto match = std::find_if(node_ptr->events.begin(), node_ptr->events.end(), [&](const auto& e) {
            return e.first == *host.event_ids[index];
        });
        if (match != node_ptr->events.end()) import = match->second;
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
    const auto* node = runtime.find_ptr(id);
    if (!node) return callbacks;
    callbacks.handler = node->input_handler;
    if (event_id) {
        const auto match = std::ranges::find(node->events, *event_id,
                                            &std::pair<uint32_t, CallbackImport>::first);
        if (match != node->events.end() && match->second.role == CallbackRole::EventInput)
            callbacks.import = match->second;
    }
    return callbacks;
}

std::vector<SimWindow::State::InputCallbacks> SimWindow::State::input_route(NodeId id, BuiltinEventId kind) const {
    const auto event_id = hir_input_event(kind);
    std::vector<InputCallbacks> route;
    for (; id != kNoNode; id = layout.get(id).parent)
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
        const auto parent = layout.get(id).parent;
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
        const auto* retained = s.retain_unit(owned);
        ++s.eval_epoch;
        plans = s.plan_template(retained, retained->templates.front(), {}, 1);
    } catch (...) {
        s.host = std::move(previous_host);
        throw;
    }
    size_t total_nodes = plans.size() > 1 ? 1 : 0;
    size_t total_strings = 0;
    size_t total_subs = 0;
    const auto tally = [&](const auto& self, const State::PlannedNode& n) -> void {
        ++total_nodes;
        total_strings += n.name.size() + n.text.size() + n.role_description.size();
        total_subs += n.properties.size() + n.groups.size();
        for (const auto& c : n.direct_children) self(self, c);
        for (const auto& g : n.groups) {
            for (const auto& inst : g.instances) {
                for (const auto& c : inst) self(self, c);
            }
        }
    };
    for (const auto& p : plans) tally(tally, p);
    s.layout.reserve_frame(total_nodes, total_strings, total_nodes);
    s.subscriptions.reserve_for_count(static_cast<size_t>(s.next_subscription) + total_subs);

    NodeId parent = kNoNode;
    if (plans.size() > 1) {
        NodeSpec wrapper;
        wrapper.role = Role::Group;
        parent = s.layout.create_node(kNoNode, std::move(wrapper));
        s.layout.get(parent).hir_owned = true;
    }
    (void)s.mount_nodes(parent, kNoNode, std::move(plans));
    (void)s.finish_frame(*this, start);
}

NodeId SimWindow::create_node(NodeId parent, NodeSpec spec, NodeId before) {
    require(!state_->layout.is_hir_node(parent), "HIR owns its child order");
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
        const auto parent = s.layout.require_node(id).parent;
        require(!s.layout.is_hir_node(parent), "HIR owns its child order");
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
    require(!state_->layout.is_hir_node(parent), "HIR owns its child order");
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
        auto style = state_->layout.effective_style(id);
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
    State::Expression expr;
    expr.owned_deps.push_back(signal);
    state_->subscribe(id, State::Property{property, tier, std::move(expr)});
}

void SimWindow::set_signal(SignalId id, Literal value) {
    auto& s = *state_;
    const auto& signal = s.signal(id);
    require(signal.value.codec_id == value.codec_id, "SimWindow signal codec changed");
    if (signal.value == value) return;
    if (signal.subscriptions.empty()) {
        s.signal(id).value = std::move(value);
        ++s.eval_epoch;
        return;
    }

    const bool top_level = !s.setting_signal;
    std::vector<State::SubscriptionId> local_pending;
    std::vector<State::SignalUpdate> local_updates;
    State::SignalUpdatePayloads local_payloads;
    if (top_level) {
        s.setting_signal = true;
        local_pending = std::move(s.pending_scratch);
        local_updates = std::move(s.updates_scratch);
        local_payloads = std::move(s.payloads_scratch);
    }
    struct SignalScope {
        State& st;
        bool top;
        std::vector<State::SubscriptionId>& pend;
        std::vector<State::SignalUpdate>& upds;
        State::SignalUpdatePayloads& payloads;
        ~SignalScope() {
            ++st.eval_epoch;
            if (top) {
                pend.clear();
                upds.clear();
                payloads.clear();
                st.pending_scratch = std::move(pend);
                st.updates_scratch = std::move(upds);
                st.payloads_scratch = std::move(payloads);
                st.setting_signal = false;
            }
        }
    } scope{s, top_level, local_pending, local_updates, local_payloads};

    ++s.eval_epoch;
    local_pending.assign(signal.subscriptions.begin(), signal.subscriptions.end());
    local_updates.clear();
    local_payloads.clear();
    if (local_updates.capacity() < local_pending.size()) local_updates.reserve(local_pending.size());

    const auto is_paint_prop = [](PropertyId pid) noexcept {
        using enum PropertyId;
        return pid == Bg || pid == Color || pid == BorderColor ||
               pid == Shadow || pid == Radius || pid == Backdrop;
    };

    // Existing expressions and incoming subtrees see the same proposed value.
    const State::ProposedSignal proposed{id, value};
    for (auto subscription : local_pending) {
        const auto& binding = s.subscriptions.at(subscription);
        if (binding.property) {
            const auto& p = *binding.property;
            if (p.expression.pure_id != 0) {
                const uint32_t pid = p.expression.pure_id;
                auto& memo = s.pure_memos[pid - 1];
                if (memo.epoch != s.eval_epoch) {
                    (void)s.evaluate(p.expression, &proposed);
                }
                const auto& m = s.pure_memos[pid - 1];
                check_property(p.id, p.tier, m.value);
                if (p.id == PropertyId::Text) {
                    auto& mut_m = s.pure_memos[pid - 1];
                    if (!mut_m.has_fingerprint) {
                        mut_m.fingerprint = TextFingerprint::of(mut_m.value.text);
                        mut_m.has_fingerprint = true;
                    }
                    local_updates.push_back({subscription, pid, p.id, State::SignalUpdate::Kind::TextMemo});
                    continue;
                }
                if (is_paint_prop(p.id)) {
                    const uint32_t raw = low(m.value);
                    if (p.id == PropertyId::Radius && !std::isfinite(std::bit_cast<float>(raw)))
                        throw std::invalid_argument("invalid UI style");
                    local_updates.push_back({subscription, raw, p.id, State::SignalUpdate::Kind::PaintProp});
                    continue;
                }
            }

            auto result = p.expression.unit ? s.evaluate(p.expression, &proposed) : value;
            check_property(p.id, p.tier, result);
            if (p.id == PropertyId::Text) {
                const uint32_t idx = static_cast<uint32_t>(local_payloads.texts.size());
                const auto fp = TextFingerprint::of(result.text);
                local_payloads.texts.push_back({std::move(result.text), fp});
                local_updates.push_back({subscription, idx, p.id, State::SignalUpdate::Kind::TextOwned});
            } else if (p.id == PropertyId::Cursor) {
                local_updates.push_back({subscription, 0, p.id, State::SignalUpdate::Kind::Cursor, cursor_style(result)});
            } else if (is_paint_prop(p.id)) {
                const uint32_t raw = low(result);
                if (p.id == PropertyId::Radius && !std::isfinite(std::bit_cast<float>(raw)))
                    throw std::invalid_argument("invalid UI style");
                local_updates.push_back({subscription, raw, p.id, State::SignalUpdate::Kind::PaintProp});
            } else {
                Style check_style = s.layout.effective_style(binding.node);
                apply_style(check_style, p.id, result);
                LayoutPipeline::validate_style(check_style);
                const uint32_t idx = static_cast<uint32_t>(local_payloads.literals.size());
                local_payloads.literals.push_back(std::move(result));
                local_updates.push_back({subscription, idx, p.id, State::SignalUpdate::Kind::StyleProp});
            }
        } else {
            const auto& group = s.runtime.at(binding.node).groups[binding.group];
            if (auto plan = s.plan_sync_group(group, &proposed)) {
                const uint32_t idx = static_cast<uint32_t>(local_payloads.plans.size());
                local_payloads.plans.push_back(std::move(*plan));
                local_updates.push_back({subscription, idx, PropertyId::Bg, State::SignalUpdate::Kind::GroupSync});
            }
        }
    }

    s.signal(id).value = std::move(value);
    for (auto& update : local_updates) {
        // An earlier structural update may have removed this subscription.
        const auto* binding = s.subscriptions.find_ptr(update.subscription);
        if (!binding) continue;
        switch (update.kind) {
        case State::SignalUpdate::Kind::PaintProp: {
            Paint paint = s.layout.require_node(binding->node).paint;
            switch (update.prop_id) {
            case PropertyId::Bg: paint.bg = update.payload; break;
            case PropertyId::Color: paint.color = update.payload; break;
            case PropertyId::BorderColor: paint.border_color = update.payload; break;
            case PropertyId::Shadow: paint.shadow = update.payload; break;
            case PropertyId::Radius: paint.radius = std::bit_cast<float>(update.payload); break;
            case PropertyId::Backdrop: paint.backdrop = update.payload; break;
            default: break;
            }
            s.layout.set_paint(binding->node, paint);
            break;
        }
        case State::SignalUpdate::Kind::TextMemo: {
            const auto& m = s.pure_memos[update.payload - 1];
            s.layout.set_text_prehashed(binding->node, m.value.text, m.fingerprint);
            break;
        }
        case State::SignalUpdate::Kind::TextOwned: {
            const auto& tp = local_payloads.texts[update.payload];
            s.layout.set_text_prehashed(binding->node, tp.text, tp.fingerprint);
            break;
        }
        case State::SignalUpdate::Kind::Cursor:
            set_cursor(binding->node, update.cursor);
            break;
        case State::SignalUpdate::Kind::StyleProp: {
            auto style = s.layout.effective_style(binding->node);
            apply_style(style, update.prop_id, local_payloads.literals[update.payload]);
            set_style(binding->node, style);
            break;
        }
        case State::SignalUpdate::Kind::GroupSync:
            s.apply_sync_group(binding->node, binding->group, std::move(local_payloads.plans[update.payload]));
            break;
        }
    }
    s.flush_input_events(*this);
}

void SimWindow::on(NodeId id, EventKind event, EventHandler handler) {
    (void)state_->layout.require_node(id);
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
    for (; id != kNoNode; id = state_->layout.get(id).parent) {
        if (state_->layout.get(id).inactive) return false;
    }
    return true;
}

bool SimWindow::click_by_role(Role role, std::string_view name) {
    const auto start = std::chrono::steady_clock::now();
    require(!state_->dispatching && !state_->updating_frame, "nested SimWindow event");
    NodeId match = kNoNode;
    const auto search = [&](const auto& self, NodeId id) -> bool {
        const auto& n = state_->layout.get(id);
        if (n.inactive) return true;
        if (n.role == role && state_->layout.node_name(id, n) == name) {
            if (match != kNoNode) return false;
            match = id;
        }
        for (NodeId child = n.first_child; child != kNoNode; child = state_->layout.get(child).next_sibling) {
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
    require(state_->layout.require_node(id).primitive == PrimitiveKind::Input, "SimWindow input requires an Input node");
    const std::string value(text);
    set_text(id, value);
    state_->dispatch(*this, {EventKind::Input, id, value});
    (void)state_->finish_frame(*this, start);
}

void SimWindow::scroll_node(NodeId id, float dx, float dy) {
    const auto start = std::chrono::steady_clock::now();
    require(!state_->dispatching && !state_->updating_frame, "nested SimWindow event");
    if (!is_interactive(id) && layout().contains(id)) return;
    const auto& node = state_->layout.require_node(id);
    require(node.primitive == PrimitiveKind::Scroll || node.primitive == PrimitiveKind::VirtualList,
            "SimWindow scroll requires a scrolling node");
    auto style = state_->layout.effective_style(id);
    style.composite.scroll_x += dx;
    style.composite.scroll_y += dy;
    set_style(id, style);
    state_->dispatch(*this, {EventKind::Scroll, id, {}, dx, dy});
    (void)state_->finish_frame(*this, start);
}

void SimWindow::on_input_event(NodeId id, InputHandler handler) {
    (void)state_->layout.require_node(id);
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
        const auto& node = state_->layout.get(id);
        if (node.inactive || node.composite.opacity <= 0) return kNoNode;
        const auto& box = node.hitbox_rect;
        const bool inside = x >= box.x && y >= box.y && x < box.x + box.w && y < box.y + box.h;
        if (!inside && (node.primitive == PrimitiveKind::Scroll || node.primitive == PrimitiveKind::VirtualList))
            return kNoNode;
        NodeId top = kNoNode;
        uint32_t rank = 0;
        for (NodeId child = node.first_child; child != kNoNode; child = state_->layout.get(child).next_sibling) {
            const auto child_rank = state_->layout.get(child).hitbox_z;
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
    (void)state_->layout.require_node(id);
    require(style <= CursorStyle::NotAllowed, "invalid cursor style");
    auto& cursor = state_->runtime[id].cursor;
    if (cursor == style) return;
    state_->dirty_cursors.insert(id);
    cursor = style;
}

CursorStyle SimWindow::cursor_at(float x, float y) const {
    auto target = state_->pointer_capture;
    if (!is_interactive(target)) target = hit_test(x, y);
    for (; target != kNoNode; target = state_->layout.get(target).parent) {
        if (const auto* found = state_->runtime.find_ptr(target);
            found && found->cursor) return *found->cursor;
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
    const auto& box = state_->layout.require_node(target).hitbox_rect;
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
    const auto kind = state_->layout.require_node(id).primitive;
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
        const auto* it = state_->runtime.find_ptr(id);
        if (!is_interactive(id) || !it || !it->text_input) return false;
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
            return state_->layout.get(node).hitbox_rect;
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
        if (op.opcode == KOVA_MOUNT_CREATE_NODE) {
            out << ",\"parent\":" << op.payload.create.placement.parent
                << ",\"before\":" << op.payload.create.placement.before
                << ",\"slot\":" << op.payload.create.structural_slot_id;
        } else if (op.opcode == KOVA_MOUNT_MOVE_NODE) {
            out << ",\"parent\":" << op.payload.move.parent << ",\"before\":" << op.payload.move.before;
        } else if (op.opcode == KOVA_MOUNT_SET_TEXT) {
            out << ",\"text\":";
            json_string(out, batch.string(op.payload.text.text));
        } else if (op.opcode == KOVA_MOUNT_SET_NAME) {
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

} // namespace kova::ui

namespace {
struct TransferTicket {
    int64_t status = -1; // -1 pending, -2 failed, otherwise the encoded length.
    kova::ui::TransferBytes bytes;
};
using SharedTransferTicket = std::shared_ptr<TransferTicket>;
} // namespace

extern "C" uintptr_t kova_transfer_write(const kova::ui::Transfer* endpoint,
                                          const uint8_t* data, size_t size) noexcept {
    if (!endpoint || !endpoint->write_clipboard || !data) return 0;
    try {
        auto decoded = kova::ui::decode_transfer({data, size});
        if (!decoded || decoded->empty()) return 0;
        auto ticket = std::make_unique<SharedTransferTicket>(std::make_shared<TransferTicket>());
        (*ticket)->status = endpoint->write_clipboard(*decoded) ? 0 : -2;
        return reinterpret_cast<uintptr_t>(ticket.release());
    } catch (...) { return 0; }
}

extern "C" uintptr_t kova_transfer_read(const kova::ui::Transfer* endpoint) noexcept {
    if (!endpoint || !endpoint->read_clipboard) return 0;
    try {
        auto ticket = std::make_unique<SharedTransferTicket>(std::make_shared<TransferTicket>());
        endpoint->read_clipboard([weak = std::weak_ptr<TransferTicket>(*ticket)](auto data) {
            const auto live = weak.lock();
            if (!live || live->status != -1) return;
            live->status = -2;
            if (data) {
                try {
                    if (auto bytes = kova::ui::encode_transfer(*data)) {
                        live->bytes = std::move(*bytes);
                        live->status = static_cast<int64_t>(live->bytes.size());
                    }
                } catch (...) {}
            }
        });
        return reinterpret_cast<uintptr_t>(ticket.release());
    } catch (...) { return 0; }
}

extern "C" int64_t kova_transfer_poll(uintptr_t ticket) noexcept {
    return ticket ? (*reinterpret_cast<SharedTransferTicket*>(ticket))->status : -2;
}

extern "C" int32_t kova_transfer_copy(uintptr_t ticket, uint8_t* out, size_t size) noexcept {
    if (!ticket || !out) return 0;
    const auto& request = **reinterpret_cast<SharedTransferTicket*>(ticket);
    if (request.status < 0 || size != request.bytes.size()) return 0;
    std::ranges::copy(request.bytes, out);
    return 1;
}

extern "C" void kova_transfer_destroy(uintptr_t ticket) noexcept {
    delete reinterpret_cast<SharedTransferTicket*>(ticket);
}
