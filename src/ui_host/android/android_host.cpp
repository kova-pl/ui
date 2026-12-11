#include "kova/ui_host/android_host.hpp"
#include <cmath>
#include <cstring>
#include <stdexcept>
namespace kova::ui_host { namespace { constexpr auto kMaxFrame = size_t(std::numeric_limits<int32_t>::max()); class Frame { public:
explicit Frame(bool editing) { put(kAndroidMountMagic); put(uint32_t{0}); put(uint32_t{0}); put(uint32_t(editing)); }
void command(AndroidMountOpcode op, ui::NodeId id) { if (!id) throw std::invalid_argument("Android mount operation has no node"); put(op); put(id); ++count_; }
template <class T> void put(const T& v) { put_bytes(std::as_bytes(std::span(&v, 1))); } void string(std::string_view v) {
if (v.size() > kMaxFrame) throw std::length_error("Android mount string too large"); put(uint32_t(v.size())); put_bytes(std::as_bytes(std::span(v))); }
std::span<const std::byte> seal() { const auto sz = uint32_t(bytes_.size()); std::memcpy(bytes_.data() + 4, &sz, 4); std::memcpy(bytes_.data() + 8, &count_, 4);
return bytes_; } private: void put_bytes(std::span<const std::byte> b) {
if (b.size() > kMaxFrame - bytes_.size()) throw std::length_error("Android mount frame too large"); bytes_.insert(bytes_.end(), b.begin(), b.end()); }
std::vector<std::byte> bytes_; uint32_t count_ = 0; }; void encode(Frame& f, ui::MountBatch batch, const KovaMountOp& op) { using enum AndroidMountOpcode;
switch (static_cast<ui::MountOpcode>(op.opcode)) { case ui::MountOpcode::CreateNode: { const auto& c = op.payload.create;
if (c.primitive > uint8_t(ui::PrimitiveKind::Overlay) || !ui::valid_role(static_cast<ui::Role>(c.role))) throw std::invalid_argument("invalid Android node kind");
f.command(Create, op.node_id); f.put(c.placement); f.put(c.primitive); f.put(c.role); f.put(c.boundary_flags); f.string(batch.string(c.name)); break; }
case ui::MountOpcode::RemoveNode: f.command(Remove, op.node_id); break; case ui::MountOpcode::MoveNode: f.command(Move, op.node_id); f.put(op.payload.move); break;
case ui::MountOpcode::SetComposite: if (!kova_scene_valid_composite(&op.payload.composite)) throw std::invalid_argument("non-finite Android mount composite");
f.command(Composite, op.node_id); f.put(op.payload.composite); break; case ui::MountOpcode::SetPaint:
if (!kova_scene_valid_paint(&op.payload.paint)) throw std::invalid_argument("non-finite Android mount paint");
f.command(Paint, op.node_id); f.put(op.payload.paint); break; case ui::MountOpcode::SetBounds: { const auto& b = op.payload.bounds;
if (!kova_scene_valid_rect_xywh(b.rect.x, b.rect.y, b.rect.w, b.rect.h) || !std::isfinite(b.border_width) || b.border_width < 0)
throw std::invalid_argument("invalid Android mount bounds"); f.command(Bounds, op.node_id); f.put(b); break; } case ui::MountOpcode::SetText: {
const auto& t = op.payload.text; if (!std::isfinite(t.font_size) || t.font_size <= 0) throw std::invalid_argument("invalid Android mount text");
f.command(Text, op.node_id); f.put(t.font_token); f.put(t.font_size); f.string(batch.string(t.text)); break; }
case ui::MountOpcode::SetRepaintLayer: f.command(RepaintLayer, op.node_id); f.put(uint8_t(op.payload.repaint_layer != 0)); break;
case ui::MountOpcode::SetName: (void)batch.string(op.payload.name); break; case ui::MountOpcode::SetTextSpans: {
const auto sp = batch.text_spans(op.payload.text_spans); f.command(TextSpans, op.node_id); f.put(uint32_t(sp.size())); for (const auto& s : sp) f.put(s); break; }
default: throw std::invalid_argument("unknown Android mount opcode"); } } void encode(Frame& f, const AndroidMountUpdate& upd) { std::visit([&](const auto& v) {
using T = std::decay_t<decltype(v)>; if constexpr (std::is_same_v<T, AndroidScroll>) {
if (!std::isfinite(v.x) || !std::isfinite(v.y)) throw std::invalid_argument("non-finite Android scroll offset");
f.command(AndroidMountOpcode::Scroll, v.id); f.put(v.x); f.put(v.y); f.put(uint8_t(v.resync)); } else if constexpr (std::is_same_v<T, AndroidDialogUpdate>) {
if (v.mode > AndroidDialog::BottomSheet) throw std::invalid_argument("invalid Android dialog mode");
f.command(AndroidMountOpcode::Dialog, v.id); f.put(v.mode); f.string(v.title); } else { f.command(AndroidMountOpcode::GpuSurface, v.id); f.put(uint8_t(v.attached));
} }, upd); } } AndroidNativeHost::State::State(AndroidHostPlatform p) : platform(std::move(p)) {
if (!platform.submit || !platform.measure) throw std::invalid_argument("Android host requires a mounter and text measurer");
scene = kova_scene_create(KOVA_SCENE_FLAG_NONE); } AndroidNativeHost::State::~State() { kova_scene_destroy(scene); }
ui::ShapedText AndroidNativeHost::State::measure_text(std::string_view text, uint32_t tok, float sz, float w) const {
if (!std::isfinite(sz) || sz <= 0 || std::isnan(w) || w < 0) throw std::invalid_argument("invalid Android text measurement dimensions");
return platform.measure(text, tok, sz, w); } void AndroidNativeHost::State::set_human_editing(bool e) noexcept {
human_editing.store(e); std::scoped_lock lk(scene_mutex); kova_scene_set_global_editing(scene, e); } bool AndroidNativeHost::State::is_human_editing() const {
return human_editing.load() || has_marked_text() || (platform.human_editing && platform.human_editing()); }
bool AndroidNativeHost::State::has_marked_text() const { return platform.has_marked_text && platform.has_marked_text(); }
ui::AgentDecision AndroidNativeHost::State::confirm(std::string_view p, ui::AgentDeadline dl, std::stop_token c) const {
return platform.confirm ? platform.confirm(p.empty() ? "Confirm agent action" : p, dl, c) : ui::AgentDecision::Deny; }
AndroidNativeHost::AndroidNativeHost(AndroidHostPlatform p) : state_(std::make_shared<State>(std::move(p))) {}
void AndroidNativeHost::apply(ui::MountBatch batch, std::span<const AndroidMountUpdate> updates) { const bool ed = state_->is_human_editing(); Frame f(ed);
for (uint32_t i = 0; i < batch.size(); ++i) encode(f, batch, batch.op(i)); for (const auto& u : updates) encode(f, u); const auto sealed = f.seal(); {
std::scoped_lock lk(state_->scene_mutex); kova_scene_set_global_editing(state_->scene, ed); if (batch.size() > 0) { const auto b = batch.bytes();
if (kova_scene_apply_mount_batch(state_->scene, reinterpret_cast<const uint8_t*>(b.data()), b.size(), nullptr) != KOVA_SCENE_OK)
throw std::invalid_argument("invalid Android MountBatch topology"); } else if (!ed) { (void)kova_scene_flush_deferred_text(state_->scene); } }
state_->platform.submit(sealed); }
ui::ShapedText AndroidNativeHost::measure_text(std::string_view t, uint32_t tok, float sz, float w) const { return state_->measure_text(t, tok, sz, w); }
void AndroidNativeHost::set_human_editing(bool e) noexcept { state_->set_human_editing(e); }
bool AndroidNativeHost::is_human_editing() const { return state_->is_human_editing(); }
bool AndroidNativeHost::has_marked_text() const { return state_->has_marked_text(); } void AndroidNativeHost::flush_deferred_text() { apply({}); }
ui::AgentDecision AndroidNativeHost::confirm(std::string_view p, ui::AgentDeadline dl, std::stop_token c) const { return state_->confirm(p, dl, c); }
size_t AndroidNativeHost::node_count() const noexcept { std::scoped_lock lk(state_->scene_mutex); return kova_scene_node_count(state_->scene); }
std::vector<ui::TextSpanRun> AndroidNativeHost::text_spans_of(ui::NodeId id) const { std::scoped_lock lk(state_->scene_mutex);
if (!kova_scene_contains(state_->scene, id)) throw std::out_of_range("missing Android scene node"); uint32_t cnt = 0;
const auto* p = kova_scene_node_text_spans(state_->scene, id, &cnt); return (p && cnt) ? std::vector<ui::TextSpanRun>(p, p + cnt) : std::vector<ui::TextSpanRun>{}; }
std::optional<ui::NodeId> AndroidNativeHost::hit_test(ui::Viewport vp, float x, float y) const {
if (!kova_scene_valid_viewport(vp.w, vp.h)) throw std::invalid_argument("invalid Android hit-test viewport"); std::scoped_lock lk(state_->scene_mutex);
const uint32_t h = kova_scene_hit_test(state_->scene, 0.0f, 0.0f, vp.w, vp.h, x, y, nullptr, nullptr, nullptr);
return h ? std::optional<ui::NodeId>(h) : std::nullopt; }
bool AndroidNativeHost::set_virtual_ax_subtree(ui::NodeId host_node, std::span<const KovaVirtualAxItemC> items) {
std::scoped_lock lk(state_->scene_mutex); return kova_scene_set_virtual_ax_subtree(state_->scene, host_node, items.data(), uint32_t(items.size())); }
std::vector<ui::ProjectedAccessNode> AndroidNativeHost::virtual_ax_children(ui::NodeId host_node) const {
std::scoped_lock lk(state_->scene_mutex); KovaSceneNodeSnapshotC sn{}; if (!kova_scene_get_node(state_->scene, host_node, &sn)) return {};
const uint32_t vc = kova_scene_virtual_ax_children(state_->scene, host_node, nullptr, 0); std::vector<uint32_t> vids(vc);
if (vc) (void)kova_scene_virtual_ax_children(state_->scene, host_node, vids.data(), vc); std::vector<ui::ProjectedAccessNode> out;
for (uint32_t vid : vids) { KovaVirtualAxItemC vi{}; if (!kova_scene_get_virtual_ax_item(state_->scene, host_node, vid, &vi)) continue;
ui::AccessibilityMetadata md{vi.heading_level ? std::optional<uint8_t>(vi.heading_level) : std::nullopt, {}};
ui::Rect wb{sn.bounds.x + vi.local_bounds.x, sn.bounds.y + vi.local_bounds.y, vi.local_bounds.w, vi.local_bounds.h};
out.push_back({{{vi.stable_key_utf8, vi.stable_key_len}, static_cast<ui::Role>(vi.role), {vi.label_utf8, vi.label_len}, {vi.value_utf8, vi.value_len}, std::move(md), vi.local_bounds}, wb}); }
return out; } std::string AndroidNativeHost::accessibility_tree_json() const { std::scoped_lock lk(state_->scene_mutex);
return scene_read_json([&](char* b, size_t c) { return kova_scene_accessibility_json(state_->scene, false, b, c); }); }
std::string AndroidNativeHost::agent_snapshot() const { std::scoped_lock lk(state_->scene_mutex);
return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_snapshot_json(state_->scene, b, c); }); }
std::string AndroidNativeHost::agent_query(std::string_view r) const { std::scoped_lock lk(state_->scene_mutex);
return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_query_json(state_->scene, r.data(), r.size(), b, c); }); }
std::string AndroidNativeHost::agent_act(std::string_view r) { std::scoped_lock lk(state_->scene_mutex);
kova_scene_set_global_editing(state_->scene, state_->is_human_editing());
return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_act_json(state_->scene, r.data(), r.size(), b, c); }); } }
