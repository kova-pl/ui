#include "kova/ui/accessibility_json.hpp"
#include "kova/ui/sim_window.hpp"

#include <algorithm>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <memory>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace kova::ui {
namespace {

void require(bool valid, const char* message) {
    if (!valid) throw std::invalid_argument(message);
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
    constexpr std::string_view prefix = "application/x-kova-";
    if (mime == kTransferEnvelope || mime.size() <= prefix.size() || mime.size() > 127 ||
        !mime.starts_with(prefix)) return false;
    return std::ranges::all_of(mime.substr(prefix.size()), [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
    });
}

namespace {
constexpr size_t max_transfer_items = 256, max_transfer_formats = 64;
constexpr uint8_t transfer_magic[] = {'K', 'V', 'T', '1'};
} // namespace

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


std::string SimWindow::trace_json() const {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    write_trace(out, *this);
    auto result = out.str();
    if (!result.empty() && result.back() == '\n') result.pop_back();
    return result;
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
        "SetText", "SetRepaintLayer", "SetName", "SetTextSpans",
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
