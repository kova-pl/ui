#include "kova/ui_host/gpui_embed.hpp"
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
namespace kova::ui_host {
namespace {
using namespace ui;
void require(bool c, const char* m) { if (!c) throw std::invalid_argument(m); }
template <class... N> bool finite(N... v) noexcept { return (std::isfinite(v) && ...); }
struct ScopedFlag { bool& f; explicit ScopedFlag(bool& b) : f(b) { f = true; } ~ScopedFlag() { f = false; } };
} // namespace
struct GpuiEmbedSurface::Impl {
    KovaScene* scene = kova_scene_create(KOVA_SCENE_FLAG_SINGLE_ROOT);
    std::unordered_map<NodeId, std::vector<CanvasOp>> canvases;
    std::unordered_map<NodeId, std::shared_ptr<const GpuView>> textures;
    Bounds bounds{};
    KovaGpuiInput input{};
    struct Capture { NodeId node; uint64_t generation; Composite transform; float x, y, local_x, local_y; };
    std::unordered_map<uint32_t, Capture> captures;
    std::unordered_set<uint32_t> retired_pointers;
    bool painting = false;
    mutable std::mutex approval_mutex;
    std::optional<std::string> approval;
    ~Impl() { kova_scene_destroy(scene); }
    void check_mutation() const { require(!painting, "GPUI painter cannot mutate the active frame"); }
    KovaSceneNodeSnapshotC get_snap(NodeId id) const {
        KovaSceneNodeSnapshotC s{};
        if (!kova_scene_get_node(scene, id, &s)) throw std::out_of_range("missing GPUI scene node");
        return s;
    }
    void retire(NodeId id) {
        canvases.erase(id); textures.erase(id);
        std::vector<std::pair<uint32_t, Capture>> cancelled;
        for (auto it = captures.begin(); it != captures.end();) {
            if (it->second.node == id) { cancelled.push_back(*it); it = captures.erase(it); } else ++it;
        }
        for (const auto& [pid, cap] : cancelled) {
            retired_pointers.insert(pid);
            if (!input.pointer) continue;
            KovaGpuiPointerEvent ev{KOVA_GPUI_POINTER_CANCEL, pid, 0, 0, cap.x, cap.y, 0.0f, 0.0f, 0};
            input.pointer(input.context, id, &ev, cap.local_x, cap.local_y);
        }
    }
    KovaRenderPassBatchC build_pass() const {
        KovaRenderPassBatchC b{};
        (void)kova_scene_build_render_pass(scene, bounds.x, bounds.y, bounds.w, bounds.h, &b);
        return b;
    }
};
GpuiEmbedSurface::GpuiEmbedSurface() : impl_(std::make_unique<Impl>()) {}
GpuiEmbedSurface::~GpuiEmbedSurface() = default;
void GpuiEmbedSurface::set_bounds(Bounds b) {
    impl_->check_mutation();
    require(kova_scene_valid_rect_xywh(b.x, b.y, b.w, b.h), "invalid GPUI element bounds");
    if (impl_->bounds == b) return;
    impl_->bounds = b;
    kova_scene_mark_geometry_dirty(impl_->scene);
}
Bounds GpuiEmbedSurface::bounds() const noexcept { return impl_->bounds; }
void GpuiEmbedSurface::apply(MountBatch batch) {
    auto& s = *impl_; s.check_mutation();
    const auto bytes = batch.bytes();
    KovaSceneApplyStatsC st{};
    require(kova_scene_apply_mount_batch(s.scene, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &st) == KOVA_SCENE_OK,
            "invalid GPUI MountBatch");
    if (st.retired_count > 0) {
        std::vector<uint32_t> ret(st.retired_count);
        const uint32_t n = kova_scene_retired_nodes(s.scene, ret.data(), st.retired_count);
        for (uint32_t i = 0; i < n; ++i) s.retire(ret[i]);
    }
}
void GpuiEmbedSurface::set_canvas(NodeId id, std::span<const CanvasOp> ops) {
    impl_->check_mutation();
    require(impl_->get_snap(id).primitive == uint8_t(PrimitiveKind::Canvas), "GPUI canvas operations require a Canvas node");
    for (const auto& op : ops) {
        require(op.kind <= KOVA_GPUI_CANVAS_FILL_ELLIPSE && finite(op.stroke_width) && op.stroke_width >= 0 &&
                (op.kind == KOVA_GPUI_CANVAS_LINE
                    ? finite(op.rect.x, op.rect.y, op.rect.w, op.rect.h, op.rect.x + op.rect.w, op.rect.y + op.rect.h)
                    : kova_scene_valid_rect_xywh(op.rect.x, op.rect.y, op.rect.w, op.rect.h)), "invalid GPUI canvas operation");
    }
    if (ops.empty()) impl_->canvases.erase(id); else impl_->canvases[id].assign(ops.begin(), ops.end());
}
void GpuiEmbedSurface::set_texture(NodeId id, GpuView tex) {
    auto& s = *impl_; s.check_mutation();
    const auto snap = s.get_snap(id);
    if (!tex.handle) { s.textures.erase(id); return; }
    require(tex.kind <= KOVA_GPUI_TEXTURE_WGPU && tex.width && tex.height && bool(tex.retain) == bool(tex.release), "invalid GPUI texture");
    struct Retained { GpuView v; explicit Retained(GpuView t) : v(t) { if (v.retain) v.retain(v.owner); } ~Retained() { if (v.release) v.release(v.owner); } };
    const auto owner = std::make_shared<Retained>(tex);
    KovaSceneNodeSnapshotC cur{};
    if (kova_scene_get_node(s.scene, id, &cur) && cur.generation == snap.generation)
        s.textures[id] = std::shared_ptr<const GpuView>(owner, &owner->v);
}
void GpuiEmbedSurface::paint(const KovaGpuiPainter& p) {
    auto& s = *impl_; s.check_mutation();
    const ScopedFlag guard(s.painting);
    const auto pass = s.build_pass();
    for (uint32_t i = 0; i < pass.count; ++i) {
        const auto& op = pass.ops[i];
        if (!op.visible) continue;
        const KovaGpuiPaintContext ctx{op.node_id, op.world_bounds, op.clip_rect, op.local_bounds, op.world_transform};
        if (p.box && (op.paint.bg || op.border_width || op.paint.shadow || op.paint.backdrop))
            p.box(p.context, &ctx, &op.paint, op.border_width);
        if (p.canvas) { if (const auto it = s.canvases.find(op.node_id); it != s.canvases.end() && !it->second.empty()) p.canvas(p.context, &ctx, it->second.data(), it->second.size()); }
        if (p.texture) { if (const auto it = s.textures.find(op.node_id); it != s.textures.end() && it->second) p.texture(p.context, &ctx, it->second.get()); }
        if (p.text && op.text_len > 0 && op.text_utf8) {
            const KovaGpuiText txt{op.text_utf8, op.text_len, op.font_token, op.font_size, op.paint.color, op.span_count ? op.spans : nullptr, op.span_count};
            p.text(p.context, &ctx, &txt);
        }
    }
    if (p.approval) {
        std::optional<std::string> msg;
        { std::lock_guard lk(s.approval_mutex); msg = s.approval; }
        if (msg) p.approval(p.context, s.bounds, msg->data(), msg->size());
    }
}
void GpuiEmbedSurface::set_input(KovaGpuiInput in) { impl_->check_mutation(); impl_->input = in; impl_->captures.clear(); impl_->retired_pointers.clear(); }
NodeId GpuiEmbedSurface::hit_test(float x, float y) {
    if (!finite(x, y)) return kNoNode;
    const auto b = impl_->bounds;
    return kova_scene_hit_test(impl_->scene, b.x, b.y, b.w, b.h, x, y, nullptr, nullptr, nullptr);
}
bool GpuiEmbedSurface::focus(NodeId n) { impl_->check_mutation(); if (!kova_scene_focus(impl_->scene, n)) return false; if (!n) impl_->captures.clear(); return true; }
NodeId GpuiEmbedSurface::focused_node() const noexcept { return kova_scene_focused_node(impl_->scene); }
bool GpuiEmbedSurface::pointer(const KovaGpuiPointerEvent& ev) {
    auto& s = *impl_; s.check_mutation();
    require(ev.kind <= KOVA_GPUI_POINTER_CANCEL && finite(ev.x, ev.y, ev.dx, ev.dy), "invalid GPUI pointer event");
    const auto input = s.input;
    if (!input.pointer) return false;
    (void)s.build_pass();
    if ((ev.kind == KOVA_GPUI_POINTER_UP || ev.kind == KOVA_GPUI_POINTER_CANCEL) && s.retired_pointers.erase(ev.pointer_id)) return true;
    if (ev.kind == KOVA_GPUI_POINTER_DOWN) s.retired_pointers.erase(ev.pointer_id);
    std::optional<Impl::Capture> cap;
    if (const auto it = s.captures.find(ev.pointer_id); it != s.captures.end()) cap = it->second;
    const bool cap_ev = ev.kind == KOVA_GPUI_POINTER_MOVE || ev.kind == KOVA_GPUI_POINTER_UP || ev.kind == KOVA_GPUI_POINTER_CANCEL;
    KovaRenderPassOpC op{}; bool has_reg = false; std::optional<Composite> lost_cap;
    if (cap_ev && cap) {
        has_reg = kova_scene_find_pass_op(s.scene, cap->node, &op) && op.visible != 0;
        if (!has_reg) lost_cap = cap->transform;
        if (ev.kind != KOVA_GPUI_POINTER_MOVE || lost_cap) s.captures.erase(ev.pointer_id);
    } else if (ev.kind != KOVA_GPUI_POINTER_CANCEL) {
        const auto b = s.bounds;
        has_reg = kova_scene_hit_test(s.scene, b.x, b.y, b.w, b.h, ev.x, ev.y, &op, nullptr, nullptr) != 0;
    }
    if (!has_reg && !lost_cap) return false;
    const NodeId id = has_reg ? op.node_id : cap->node;
    const Composite tf = has_reg ? op.world_transform : *lost_cap;
    float lx = 0, ly = 0;
    if (!kova_scene_inverse_map_point(&tf, ev.x, ev.y, &lx, &ly)) return false;
    const auto old_focus = focused_node();
    KovaSceneNodeSnapshotC before{};
    if (!kova_scene_get_node(s.scene, id, &before)) return false;
    auto delivered = ev;
    if (!has_reg) delivered.kind = KOVA_GPUI_POINTER_CANCEL;
    const bool handled = input.pointer(input.context, id, &delivered, lx, ly) != 0;
    KovaSceneNodeSnapshotC cur{};
    const bool same = kova_scene_get_node(s.scene, id, &cur) && cur.generation == before.generation;
    if (handled && ev.kind == KOVA_GPUI_POINTER_DOWN && same) {
        s.captures[ev.pointer_id] = {id, before.generation, tf, ev.x, ev.y, lx, ly};
        if (focused_node() == old_focus) (void)kova_scene_focus_ancestor(s.scene, id);
    } else if (handled && ev.kind == KOVA_GPUI_POINTER_MOVE && has_reg && same) {
        if (const auto it = s.captures.find(ev.pointer_id); it != s.captures.end())
            it->second = {id, before.generation, tf, ev.x, ev.y, lx, ly};
    }
    return handled;
}
bool GpuiEmbedSurface::key(const KovaGpuiKeyEvent& ev) {
    impl_->check_mutation();
    require(ev.kind <= KOVA_GPUI_IME_COMMIT && (!ev.key_len || ev.key) && (!ev.text_len || ev.text) && ev.repeat <= 1, "invalid GPUI key event");
    const NodeId foc = focused_node();
    return foc && impl_->input.key && impl_->input.key(impl_->input.context, foc, &ev) != 0;
}
void GpuiEmbedSurface::set_approval_banner(std::optional<std::string> p) { std::lock_guard lk(impl_->approval_mutex); impl_->approval = std::move(p); }
std::string GpuiEmbedSurface::agent_snapshot() const { return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_snapshot_json(impl_->scene, b, c); }); }
std::string GpuiEmbedSurface::agent_query(std::string_view r) const { return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_query_json(impl_->scene, r.data(), r.size(), b, c); }); }
std::string GpuiEmbedSurface::agent_act(std::string_view r) { return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_act_json(impl_->scene, r.data(), r.size(), b, c); }); }
} // namespace kova::ui_host
struct KovaGpuiView { kova::ui_host::GpuiEmbedSurface surface; };
namespace kova::ui_host { GpuiEmbedSurface& gpui_embed_surface(KovaGpuiView& v) noexcept { return v.surface; } }
namespace {
template <class W> int guarded(KovaGpuiView* v, W work) noexcept {
    if (!v) return KOVA_GPUI_INVALID;
    try {
        if constexpr (std::is_same_v<decltype(work(v->surface)), bool>) return work(v->surface) ? KOVA_GPUI_OK : KOVA_GPUI_UNHANDLED;
        work(v->surface); return KOVA_GPUI_OK;
    } catch (const std::invalid_argument&) { return KOVA_GPUI_INVALID; }
      catch (const std::out_of_range&) { return KOVA_GPUI_INVALID; }
      catch (...) { return KOVA_GPUI_ERROR; }
}
} // namespace
extern "C" {
KovaGpuiView* kova_gpui_view_create(uint32_t abi) { if (abi != KOVA_GPUI_ABI_VERSION) return nullptr; try { return new KovaGpuiView; } catch (...) { return nullptr; } }
void kova_gpui_view_destroy(KovaGpuiView* v) { delete v; }
int kova_gpui_view_set_bounds(KovaGpuiView* v, KovaUiRect b) { return guarded(v, [&](auto& s) { s.set_bounds(b); }); }
int kova_gpui_view_apply(KovaGpuiView* v, const void* batch, size_t len) { if (!batch && len) return KOVA_GPUI_INVALID; return guarded(v, [&](auto& s) { if (len) s.apply(kova::ui::MountBatch({static_cast<const std::byte*>(batch), len})); }); }
int kova_gpui_view_set_canvas(KovaGpuiView* v, uint32_t n, const KovaGpuiCanvasOp* ops, size_t c) { if (!ops && c) return KOVA_GPUI_INVALID; return guarded(v, [&](auto& s) { s.set_canvas(n, {ops, c}); }); }
int kova_gpui_view_set_texture(KovaGpuiView* v, uint32_t n, const KovaGpuiTexture* t) { return guarded(v, [&](auto& s) { s.set_texture(n, t ? *t : KovaGpuiTexture{}); }); }
int kova_gpui_view_paint(KovaGpuiView* v, const KovaGpuiPainter* p) { if (!p) return KOVA_GPUI_INVALID; return guarded(v, [&](auto& s) { s.paint(*p); }); }
int kova_gpui_view_set_input(KovaGpuiView* v, const KovaGpuiInput* in) { return guarded(v, [&](auto& s) { s.set_input(in ? *in : KovaGpuiInput{}); }); }
int kova_gpui_view_focus(KovaGpuiView* v, uint32_t n) { return guarded(v, [&](auto& s) { return s.focus(n); }); }
uint32_t kova_gpui_view_focused_node(const KovaGpuiView* v) { return v ? v->surface.focused_node() : 0; }
int kova_gpui_view_pointer(KovaGpuiView* v, const KovaGpuiPointerEvent* ev) { if (!ev) return KOVA_GPUI_INVALID; return guarded(v, [&](auto& s) { return s.pointer(*ev); }); }
int kova_gpui_view_key(KovaGpuiView* v, const KovaGpuiKeyEvent* ev) { if (!ev) return KOVA_GPUI_INVALID; return guarded(v, [&](auto& s) { return s.key(*ev); }); }
int kova_gpui_view_snapshot(KovaGpuiView* v, KovaGpuiJsonSink sink, void* ctx) { if (!sink) return KOVA_GPUI_INVALID; return guarded(v, [&](auto& s) { const auto j = s.agent_snapshot(); sink(ctx, j.data(), j.size()); }); }
int kova_gpui_view_query(KovaGpuiView* v, const char* json, size_t len, KovaGpuiJsonSink sink, void* ctx) { if (!json || !sink) return KOVA_GPUI_INVALID; return guarded(v, [&](auto& s) { const auto j = s.agent_query({json, len}); sink(ctx, j.data(), j.size()); }); }
int kova_gpui_view_act(KovaGpuiView* v, const char* json, size_t len, KovaGpuiJsonSink sink, void* ctx) { if (!json || !sink) return KOVA_GPUI_INVALID; return guarded(v, [&](auto& s) { const auto j = s.agent_act({json, len}); sink(ctx, j.data(), j.size()); }); }
} // extern "C"
