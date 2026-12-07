#include "kova/ui_host/android_host.hpp"

#include <cmath>

namespace kova::ui_host {
namespace {

constexpr auto max_frame_size = std::numeric_limits<int32_t>::max();

// KAM1 is little endian. The header is magic, size, count, flags (bit 0
// explicitly guards edits). Each command is u8 opcode, u32 id, then its
// opcode-specific payload. UTF-8 strings are u32 length followed by bytes.
class Frame {
public:
    explicit Frame(bool human_editing) {
        put(kAndroidMountMagic);
        put(uint32_t{0});
        put(uint32_t{0});
        put(uint32_t(human_editing));
    }

    void command(AndroidMountOpcode opcode, ui::NodeId id) {
        if (id == ui::kNoNode) throw std::invalid_argument("Android mount operation has no node");
        put(opcode);
        put(id);
        ++count_;
    }

    template<class T>
    void put(const T& value) {
        put_bytes(std::as_bytes(std::span(&value, 1)));
    }

    void string(std::string_view value) {
        if (value.size() > max_frame_size) throw std::length_error("Android mount string too large");
        put(static_cast<uint32_t>(value.size()));
        put_bytes(std::as_bytes(std::span(value)));
    }

    std::span<const std::byte> seal() {
        const auto size = static_cast<uint32_t>(bytes_.size());
        std::memcpy(bytes_.data() + 4, &size, sizeof(size));
        std::memcpy(bytes_.data() + 8, &count_, sizeof(count_));
        return bytes_;
    }

private:
    void put_bytes(std::span<const std::byte> bytes) {
        if (bytes.size() > max_frame_size - bytes_.size())
            throw std::length_error("Android mount frame too large");
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
    }

    std::vector<std::byte> bytes_;
    uint32_t count_ = 0;
};

void encode(Frame& frame, ui::MountBatch batch, KovaMountOp op) {
    using enum AndroidMountOpcode;
    switch (static_cast<ui::MountOpcode>(op.opcode)) {
    case ui::MountOpcode::CreateNode: {
        const auto& create = op.payload.create;
        if (create.primitive > uint8_t(ui::PrimitiveKind::Overlay) ||
            !ui::valid_role(static_cast<ui::Role>(create.role)))
            throw std::invalid_argument("invalid Android node kind");
        frame.command(Create, op.node_id);
        frame.put(create.placement);
        frame.put(create.primitive);
        frame.put(create.role);
        frame.put(create.boundary_flags);
        frame.string(batch.string(create.name));
        break;
    }
    case ui::MountOpcode::RemoveNode:
        frame.command(Remove, op.node_id);
        break;
    case ui::MountOpcode::MoveNode:
        frame.command(Move, op.node_id);
        frame.put(op.payload.move);
        break;
    case ui::MountOpcode::SetComposite: {
        const auto& c = op.payload.composite;
        if (!HostSceneCore::valid_composite(c))
            throw std::invalid_argument("non-finite Android mount composite");
        frame.command(Composite, op.node_id);
        frame.put(c);
        break;
    }
    case ui::MountOpcode::SetPaint:
        if (!HostSceneCore::valid_paint(op.payload.paint))
            throw std::invalid_argument("non-finite Android mount paint");
        frame.command(Paint, op.node_id);
        frame.put(op.payload.paint);
        break;
    case ui::MountOpcode::SetBounds: {
        const auto& b = op.payload.bounds;
        if (!HostSceneCore::valid_rect(b.rect) || !std::isfinite(b.border_width) || b.border_width < 0)
            throw std::invalid_argument("invalid Android mount bounds");
        frame.command(Bounds, op.node_id);
        frame.put(b);
        break;
    }
    case ui::MountOpcode::SetText: {
        const auto& text = op.payload.text;
        if (!std::isfinite(text.font_size) || text.font_size <= 0)
            throw std::invalid_argument("invalid Android mount text");
        frame.command(Text, op.node_id);
        frame.put(text.font_token);
        frame.put(text.font_size);
        frame.string(batch.string(text.text));
        break;
    }
    case ui::MountOpcode::SetRepaintLayer:
        frame.command(RepaintLayer, op.node_id);
        frame.put(uint8_t(op.payload.repaint_layer != 0));
        break;
    case ui::MountOpcode::SetName:
        (void)batch.string(op.payload.name);
        break;
    case ui::MountOpcode::SetTextSpans: {
        const auto spans = batch.text_spans(op.payload.text_spans);
        frame.command(TextSpans, op.node_id);
        frame.put(static_cast<uint32_t>(spans.size()));
        for (const auto& span : spans) frame.put(span);
        break;
    }
    default:
        throw std::invalid_argument("unknown Android mount opcode");
    }
}

void encode(Frame& frame, const AndroidMountUpdate& update) {
    std::visit([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, AndroidScroll>) {
            if (!std::isfinite(value.x) || !std::isfinite(value.y))
                throw std::invalid_argument("non-finite Android scroll offset");
            frame.command(AndroidMountOpcode::Scroll, value.id);
            frame.put(value.x);
            frame.put(value.y);
            frame.put(uint8_t(value.resync));
        } else if constexpr (std::is_same_v<T, AndroidDialogUpdate>) {
            if (value.mode > AndroidDialog::BottomSheet)
                throw std::invalid_argument("invalid Android dialog mode");
            frame.command(AndroidMountOpcode::Dialog, value.id);
            frame.put(value.mode);
            frame.string(value.title);
        } else {
            frame.command(AndroidMountOpcode::GpuSurface, value.id);
            frame.put(uint8_t(value.attached));
        }
    }, update);
}

} // namespace

AndroidNativeHost::State::State(AndroidHostPlatform platform) : platform(std::move(platform)) {
    if (!this->platform.submit || !this->platform.measure)
        throw std::invalid_argument("Android host requires a mounter and text measurer");
}

ui::ShapedText AndroidNativeHost::State::measure_text(std::string_view text, uint32_t font_token,
                                                      float font_size, float width) const {
    if (!std::isfinite(font_size) || font_size <= 0 || std::isnan(width) || width < 0)
        throw std::invalid_argument("invalid Android text measurement dimensions");
    return platform.measure(text, font_token, font_size, width);
}

void AndroidNativeHost::State::set_human_editing(bool editing) noexcept { human_editing.store(editing); }

bool AndroidNativeHost::State::is_human_editing() const {
    return human_editing.load() || has_marked_text() ||
           (platform.human_editing && platform.human_editing());
}

bool AndroidNativeHost::State::has_marked_text() const {
    return platform.has_marked_text && platform.has_marked_text();
}

ui::AgentDecision AndroidNativeHost::State::confirm(std::string_view prompt,
                                                    ui::AgentHost::Time deadline,
                                                    std::stop_token cancel) const {
    if (!platform.confirm) return ui::AgentDecision::Deny;
    return platform.confirm(prompt.empty() ? "Confirm agent action" : prompt, deadline, cancel);
}

AndroidNativeHost::AndroidNativeHost(AndroidHostPlatform platform)
    : state_(std::make_shared<State>(std::move(platform))) {}

void AndroidNativeHost::apply(ui::MountBatch batch, std::span<const AndroidMountUpdate> updates) {
    Frame frame(state_->human_editing.load());
    for (uint32_t i = 0; i < batch.size(); ++i) encode(frame, batch, batch.op(i));
    for (const auto& update : updates) encode(frame, update);
    const auto sealed = frame.seal();
    {
        std::scoped_lock lock(state_->scene_mutex);
        if (batch.size() > 0) (void)state_->scene.apply(batch);
    }
    state_->platform.submit(sealed);
}

ui::ShapedText AndroidNativeHost::measure_text(std::string_view text, uint32_t font_token,
                                              float font_size, float width) const {
    return state_->measure_text(text, font_token, font_size, width);
}

void AndroidNativeHost::set_human_editing(bool editing) noexcept {
    state_->set_human_editing(editing);
}

bool AndroidNativeHost::is_human_editing() const { return state_->is_human_editing(); }

bool AndroidNativeHost::has_marked_text() const { return state_->has_marked_text(); }

void AndroidNativeHost::flush_deferred_text() { apply({}); }

ui::AgentDecision AndroidNativeHost::confirm(std::string_view prompt, ui::AgentHost::Time deadline,
                                            std::stop_token cancel) const {
    return state_->confirm(prompt, deadline, cancel);
}

size_t AndroidNativeHost::node_count() const noexcept {
    std::scoped_lock lock(state_->scene_mutex);
    return state_->scene.nodes().size();
}

std::vector<ui::TextSpanRun> AndroidNativeHost::text_spans_of(ui::NodeId id) const {
    std::scoped_lock lock(state_->scene_mutex);
    return state_->scene.get(id).text_spans;
}

std::optional<ui::NodeId> AndroidNativeHost::hit_test(ui::Viewport viewport, float x, float y) const {
    if (!HostSceneCore::valid_viewport(viewport))
        throw std::invalid_argument("invalid Android hit-test viewport");
    std::scoped_lock lock(state_->scene_mutex);
    auto& mutable_scene = const_cast<HostSceneCore&>(state_->scene);
    mutable_scene.compute_regions({0.0f, 0.0f, viewport.w, viewport.h});
    if (const auto* region = mutable_scene.hit_test(x, y)) return region->node;
    return std::nullopt;
}

} // namespace kova::ui_host
