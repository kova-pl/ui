#include "kova/ui_host/gpui_embed.hpp"
#include "kova/ui_host/host_scene_core.hpp"

#include "kova/ui/layout_pipeline.hpp"

#include <cmath>
#include <mutex>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace kova::ui_host {
namespace {

using namespace ui;

void require(bool condition, const char* message) {
    if (!condition) throw std::invalid_argument(message);
}

template <class... Numbers>
bool finite(Numbers... values) { return (std::isfinite(values) && ...); }

KovaGpuiPaintContext to_paint_context(const HostRegion& region) noexcept {
    return KovaGpuiPaintContext{
        region.node,
        region.bounds,
        region.clip,
        region.local_bounds,
        region.transform,
    };
}

class ScopedFlag {
public:
    explicit ScopedFlag(bool& flag) : flag_(flag) { flag_ = true; }
    ~ScopedFlag() { flag_ = false; }
private:
    bool& flag_;
};

} // namespace

struct GpuiEmbedSurface::Impl {
    HostSceneCore scene;
    std::unordered_map<NodeId, std::vector<CanvasOp>> canvases;
    std::unordered_map<NodeId, std::shared_ptr<const GpuView>> textures;
    Bounds bounds{};
    KovaGpuiInput input{};
    NodeId focused = kNoNode;
    struct Capture {
        NodeId node;
        uint64_t generation;
        Composite transform;
        float x, y;
        float local_x, local_y;
    };
    std::unordered_map<uint32_t, Capture> captures;
    std::unordered_set<uint32_t> retired_pointers;
    bool painting = false;
    std::unordered_map<NodeId, AgentHandle> mounts;
    std::mutex approval_mutex;
    std::optional<std::string> approval;
    std::unique_ptr<GpuiAgentBridge> agent;

    void check_mutation() const { require(!painting, "GPUI painter cannot mutate the active frame"); }

    void retire(NodeId id) {
        canvases.erase(id);
        textures.erase(id);
        if (focused == id) focused = kNoNode;
        std::vector<std::pair<uint32_t, Capture>> cancelled;
        for (auto it = captures.begin(); it != captures.end();) {
            if (it->second.node == id) {
                cancelled.push_back(*it);
                it = captures.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto& [pointer_id, capture] : cancelled) {
            retired_pointers.insert(pointer_id);
            if (!input.pointer) continue;
            KovaGpuiPointerEvent event{.kind = KOVA_GPUI_POINTER_CANCEL, .pointer_id = pointer_id,
                                      .x = capture.x, .y = capture.y};
            input.pointer(input.context, id, &event, capture.local_x, capture.local_y);
        }
        if (const auto mount = mounts.find(id); mount != mounts.end()) {
            agent->unmount(mount->second);
            mounts.erase(mount);
        }
        std::erase_if(mounts, [&](const auto& mount) { return !agent->is_live(mount.second); });
    }

    void compute_regions() { scene.compute_regions(bounds); }
};

GpuiEmbedSurface::GpuiEmbedSurface() : impl_(std::make_unique<Impl>()) {}
GpuiEmbedSurface::~GpuiEmbedSurface() = default;

void GpuiEmbedSurface::set_bounds(Bounds bounds) {
    impl_->check_mutation();
    require(HostSceneCore::valid_rect(bounds), "invalid GPUI element bounds");
    if (impl_->bounds == bounds) return;
    impl_->bounds = bounds;
    impl_->scene.mark_geometry_dirty();
}

Bounds GpuiEmbedSurface::bounds() const noexcept { return impl_->bounds; }

void GpuiEmbedSurface::apply(MountBatch batch) {
    auto& s = *impl_;
    s.check_mutation();
    const auto applied = s.scene.apply(batch);
    for (auto id : applied.retired) s.retire(id);
}

void GpuiEmbedSurface::set_canvas(NodeId id, std::span<const CanvasOp> ops) {
    impl_->check_mutation();
    const auto& node = impl_->scene.get(id);
    require(node.primitive == PrimitiveKind::Canvas, "GPUI canvas operations require a Canvas node");
    for (const auto& op : ops) {
        require(op.kind <= KOVA_GPUI_CANVAS_FILL_ELLIPSE && finite(op.stroke_width) && op.stroke_width >= 0 &&
                (op.kind == KOVA_GPUI_CANVAS_LINE ?
                    finite(op.rect.x, op.rect.y, op.rect.w, op.rect.h, op.rect.x + op.rect.w, op.rect.y + op.rect.h)
                    : HostSceneCore::valid_rect(op.rect)), "invalid GPUI canvas operation");
    }
    if (ops.empty()) {
        impl_->canvases.erase(id);
    } else {
        std::vector<CanvasOp> next(ops.begin(), ops.end());
        impl_->canvases[id].swap(next);
    }
}

void GpuiEmbedSurface::set_texture(NodeId id, GpuView texture) {
    auto& s = *impl_;
    s.check_mutation();
    const auto& node = s.scene.get(id);
    if (!texture.handle) {
        s.textures.erase(id);
        return;
    }
    require(texture.kind <= KOVA_GPUI_TEXTURE_WGPU && texture.width && texture.height &&
            bool(texture.retain) == bool(texture.release), "invalid GPUI texture");
    const auto generation = node.generation;
    struct RetainedTexture {
        GpuView value;
        explicit RetainedTexture(GpuView texture) : value(texture) {
            if (value.retain) value.retain(value.owner);
        }
        ~RetainedTexture() {
            if (value.release) value.release(value.owner);
        }
    };
    const auto owner = std::make_shared<RetainedTexture>(texture);
    const auto current = s.scene.nodes().find(id);
    if (current == s.scene.nodes().end() || current->second.generation != generation) return;
    s.textures[id] = std::shared_ptr<const GpuView>(owner, &owner->value);
}

void GpuiEmbedSurface::paint(const KovaGpuiPainter& painter) {
    auto& s = *impl_;
    s.check_mutation();
    const ScopedFlag during_paint(s.painting);
    s.compute_regions();
    for (const auto& region : s.scene.regions()) {
        if (!region.visible) continue;
        const auto context = to_paint_context(region);
        const auto& node = s.scene.nodes().at(region.node);
        if (painter.box && (node.paint.bg || node.border_width || node.paint.shadow || node.paint.backdrop))
            painter.box(painter.context, &context, &node.paint, node.border_width);
        if (painter.canvas) {
            if (const auto it = s.canvases.find(region.node); it != s.canvases.end() && !it->second.empty())
                painter.canvas(painter.context, &context, it->second.data(), it->second.size());
        }
        if (painter.texture) {
            if (const auto it = s.textures.find(region.node); it != s.textures.end() && it->second)
                painter.texture(painter.context, &context, it->second.get());
        }
        if (painter.text && !node.text.empty()) {
            const KovaGpuiText text{
                node.text.data(), node.text.size(), node.font_token, node.font_size, node.paint.color,
                node.text_spans.empty() ? nullptr : node.text_spans.data(), node.text_spans.size(),
            };
            painter.text(painter.context, &context, &text);
        }
    }
    if (painter.approval) {
        std::optional<std::string> message;
        {
            std::lock_guard lock(s.approval_mutex);
            message = s.approval;
        }
        if (message) painter.approval(painter.context, s.bounds, message->data(), message->size());
    }
}

void GpuiEmbedSurface::set_input(KovaGpuiInput input) {
    impl_->check_mutation();
    impl_->input = input;
    impl_->captures.clear();
    impl_->retired_pointers.clear();
}

NodeId GpuiEmbedSurface::hit_test(float x, float y) {
    if (!finite(x, y)) return kNoNode;
    impl_->compute_regions();
    const auto* hit = impl_->scene.hit_test(x, y);
    return hit ? hit->node : kNoNode;
}

bool GpuiEmbedSurface::focus(NodeId node) {
    auto& s = *impl_;
    s.check_mutation();
    if (node && !s.scene.contains(node)) return false;
    s.focused = node;
    if (!node) s.captures.clear();
    return true;
}

NodeId GpuiEmbedSurface::focused_node() const noexcept { return impl_->focused; }

bool GpuiEmbedSurface::pointer(const KovaGpuiPointerEvent& event) {
    auto& s = *impl_;
    s.check_mutation();
    require(event.kind <= KOVA_GPUI_POINTER_CANCEL && finite(event.x, event.y, event.dx, event.dy),
            "invalid GPUI pointer event");
    const auto input = s.input;
    if (!input.pointer) return false;
    s.compute_regions();
    if ((event.kind == KOVA_GPUI_POINTER_UP || event.kind == KOVA_GPUI_POINTER_CANCEL) &&
        s.retired_pointers.erase(event.pointer_id)) return true;
    if (event.kind == KOVA_GPUI_POINTER_DOWN) s.retired_pointers.erase(event.pointer_id);
    const auto captured = s.captures.find(event.pointer_id);
    std::optional<Impl::Capture> capture;
    if (captured != s.captures.end()) capture = captured->second;
    const bool capture_event = event.kind == KOVA_GPUI_POINTER_MOVE || event.kind == KOVA_GPUI_POINTER_UP ||
                               event.kind == KOVA_GPUI_POINTER_CANCEL;
    const HostRegion* region = nullptr;
    std::optional<Composite> lost_capture;
    if (capture_event && capture) {
        region = s.scene.find_region(capture->node);
        if (!region) lost_capture = capture->transform;
        if (event.kind != KOVA_GPUI_POINTER_MOVE || lost_capture) s.captures.erase(event.pointer_id);
    } else if (event.kind != KOVA_GPUI_POINTER_CANCEL) {
        region = s.scene.hit_test(event.x, event.y);
    }
    if (!region && !lost_capture) return false;
    const auto id = region ? region->node : capture->node;
    const auto transform = region ? region->transform : *lost_capture;
    const auto local = HostSceneCore::local_point(transform, event.x, event.y);
    if (!local) return false;
    const auto old_focus = s.focused;
    const auto generation = s.scene.nodes().at(id).generation;
    auto delivered = event;
    if (!region) delivered.kind = KOVA_GPUI_POINTER_CANCEL;
    const bool handled = input.pointer(input.context, id, &delivered, local->first, local->second) != 0;
    const auto current = s.scene.nodes().find(id);
    if (handled && event.kind == KOVA_GPUI_POINTER_DOWN &&
        current != s.scene.nodes().end() && current->second.generation == generation) {
        s.captures[event.pointer_id] = {id, generation, transform, event.x, event.y, local->first, local->second};
        if (s.focused == old_focus) {
            for (auto node = id; node != kNoNode; node = s.scene.nodes().at(node).parent) {
                if (!s.scene.nodes().at(node).focusable()) continue;
                s.focused = node;
                break;
            }
        }
    } else if (handled && event.kind == KOVA_GPUI_POINTER_MOVE && region) {
        const auto active = s.captures.find(event.pointer_id);
        if (active != s.captures.end() && current != s.scene.nodes().end() &&
            current->second.generation == generation) {
            active->second.transform = transform;
            active->second.x = event.x;
            active->second.y = event.y;
            active->second.local_x = local->first;
            active->second.local_y = local->second;
        }
    }
    return handled;
}

bool GpuiEmbedSurface::key(const KovaGpuiKeyEvent& event) {
    auto& s = *impl_;
    s.check_mutation();
    require(event.kind <= KOVA_GPUI_IME_COMMIT && (!event.key_len || event.key) &&
            (!event.text_len || event.text) && event.repeat <= 1, "invalid GPUI key event");
    const auto input = s.input;
    return s.focused && input.key && input.key(input.context, s.focused, &event) != 0;
}

GpuiAgentBridge& GpuiEmbedSurface::install_agent_bridge(std::string_view hir, std::string_view sidecar,
                                                       AgentHost host) {
    auto& s = *impl_;
    s.check_mutation();
    require(!s.agent, "GPUI surface already has an agent bridge");
    if (host.allow) {
        host.allow = [&s, allow = std::move(host.allow)](
            const AgentInvocation& call, std::string_view prompt, AgentHost::Time expiry, std::stop_token stop) {
            {
                std::lock_guard lock(s.approval_mutex);
                s.approval = prompt.empty() ? (call.reveal ? "Open this section?" : "Run this action?") : prompt;
            }
            struct Reset {
                Impl& state;
                ~Reset() {
                    std::lock_guard lock(state.approval_mutex);
                    state.approval.reset();
                }
            } reset{s};
            return allow(call, prompt, expiry, stop);
        };
    }
    s.agent = std::make_unique<GpuiAgentBridge>(hir, sidecar, std::move(host));
    return *s.agent;
}

GpuiAgentBridge* GpuiEmbedSurface::agent_bridge() noexcept { return impl_->agent.get(); }

AgentHandle GpuiEmbedSurface::mount_agent_node(NodeId node, AgentMount mount) {
    auto& s = *impl_;
    s.check_mutation();
    require(s.agent && s.scene.contains(node) && !s.mounts.contains(node),
            "agent mount requires a GPUI node with no existing binding");
    auto it = s.mounts.try_emplace(node).first;
    try {
        it->second = s.agent->mount(std::move(mount));
    } catch (...) {
        s.mounts.erase(it);
        throw;
    }
    return it->second;
}

} // namespace kova::ui_host

struct KovaGpuiView {
    kova::ui_host::GpuiEmbedSurface surface;
};

namespace kova::ui_host {

GpuiEmbedSurface& gpui_embed_surface(KovaGpuiView& view) noexcept { return view.surface; }

} // namespace kova::ui_host

namespace {

template <class Work>
int guarded(KovaGpuiView* view, Work work) noexcept {
    if (!view) return KOVA_GPUI_INVALID;
    try {
        if constexpr (std::is_same_v<decltype(work(view->surface)), bool>)
            return work(view->surface) ? KOVA_GPUI_OK : KOVA_GPUI_UNHANDLED;
        else {
            work(view->surface);
            return KOVA_GPUI_OK;
        }
    } catch (const std::invalid_argument&) {
        return KOVA_GPUI_INVALID;
    } catch (const std::out_of_range&) {
        return KOVA_GPUI_INVALID;
    } catch (...) {
        return KOVA_GPUI_ERROR;
    }
}

template <class Read>
int agent_json(KovaGpuiView* view, KovaGpuiJsonSink sink, void* context, Read read) {
    if (!sink) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& surface) {
        auto* bridge = surface.agent_bridge();
        if (!bridge) return false;
        const auto json = read(*bridge);
        sink(context, json.data(), json.size());
        return true;
    });
}

} // namespace

extern "C" {

KovaGpuiView* kova_gpui_view_create(uint32_t abi_version) {
    if (abi_version != KOVA_GPUI_ABI_VERSION) return nullptr;
    try { return new KovaGpuiView; }
    catch (...) { return nullptr; }
}

void kova_gpui_view_destroy(KovaGpuiView* view) { delete view; }

int kova_gpui_view_set_bounds(KovaGpuiView* view, KovaUiRect bounds) {
    return guarded(view, [&](auto& s) { s.set_bounds(bounds); });
}

int kova_gpui_view_apply(KovaGpuiView* view, const void* batch, size_t len) {
    if (!batch && len) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) {
        if (len) s.apply(kova::ui::MountBatch({static_cast<const std::byte*>(batch), len}));
    });
}

int kova_gpui_view_set_canvas(KovaGpuiView* view, uint32_t node, const KovaGpuiCanvasOp* ops, size_t count) {
    if (!ops && count) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) { s.set_canvas(node, {ops, count}); });
}

int kova_gpui_view_set_texture(KovaGpuiView* view, uint32_t node, const KovaGpuiTexture* texture) {
    return guarded(view, [&](auto& s) { s.set_texture(node, texture ? *texture : KovaGpuiTexture{}); });
}

int kova_gpui_view_paint(KovaGpuiView* view, const KovaGpuiPainter* painter) {
    if (!painter) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) { s.paint(*painter); });
}

int kova_gpui_view_set_input(KovaGpuiView* view, const KovaGpuiInput* input) {
    return guarded(view, [&](auto& s) { s.set_input(input ? *input : KovaGpuiInput{}); });
}

int kova_gpui_view_focus(KovaGpuiView* view, uint32_t node) {
    return guarded(view, [&](auto& s) { return s.focus(node); });
}

uint32_t kova_gpui_view_focused_node(const KovaGpuiView* view) {
    return view ? view->surface.focused_node() : 0;
}

int kova_gpui_view_pointer(KovaGpuiView* view, const KovaGpuiPointerEvent* event) {
    if (!event) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) { return s.pointer(*event); });
}

int kova_gpui_view_key(KovaGpuiView* view, const KovaGpuiKeyEvent* event) {
    if (!event) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) { return s.key(*event); });
}

int kova_gpui_view_snapshot(KovaGpuiView* view, KovaGpuiJsonSink sink, void* context) {
    return agent_json(view, sink, context, [](auto& bridge) { return bridge.snapshot(); });
}

int kova_gpui_view_query(KovaGpuiView* view, const char* json, size_t len, KovaGpuiJsonSink sink, void* context) {
    if (!json) return KOVA_GPUI_INVALID;
    return agent_json(view, sink, context, [&](auto& bridge) { return bridge.query(std::string_view(json, len)); });
}

int kova_gpui_view_act(KovaGpuiView* view, const char* json, size_t len, KovaGpuiJsonSink sink, void* context) {
    if (!json) return KOVA_GPUI_INVALID;
    return agent_json(view, sink, context, [&](auto& bridge) { return bridge.act(std::string_view(json, len)); });
}

} // extern "C"
