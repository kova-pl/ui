#pragma once
#include "kova/ui/mount_batch.hpp"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KovaScene KovaScene; enum {
KOVA_SCENE_FLAG_NONE = 0u, KOVA_SCENE_FLAG_SINGLE_ROOT = 1u << 0, KOVA_SCENE_FLAG_SPRING_COMPOSITE = 1u << 1,
KOVA_SCENE_OK = 0, KOVA_SCENE_ERR_INVALID = -1, KOVA_SCENE_ERR_NOT_FOUND = -2, KOVA_SCENE_ERR_CYCLE = -3, KOVA_SCENE_ERR_DEPTH = -4,
KOVA_DIRTY_COMPOSITE = 0, KOVA_DIRTY_PAINT = 1, KOVA_DIRTY_LAYOUT = 2, KOVA_DIRTY_TREE = 3,
KOVA_SCENE_PROP_OPACITY = 0, KOVA_SCENE_PROP_SCROLL_X = 1, KOVA_SCENE_PROP_SCROLL_Y = 2
}; typedef struct KovaSceneApplyStatsC { uint32_t op_count, dirty_composite, dirty_paint, dirty_layout, dirty_tree;
uint32_t creates, removes, moves, bounds_ops, text_ops, paint_ops;
uint32_t repaint_layer_ops, composite_ops, retired_count, structural, geometry_changed; } KovaSceneApplyStatsC;
typedef struct KovaSceneNodeSnapshotC { uint64_t generation; uint32_t id, parent, depth, structural_slot_id;
uint8_t primitive, role, boundary_flags, heading_level, repaint_layer, tabular_nums, focusable, pad0;
KovaUiRect bounds; float border_width; uint32_t paint_order; KovaMountComposite target_composite, presented_composite; KovaMountPaint paint;
uint32_t font_token; float font_size, text_origin_x, text_origin_y;
uint32_t prepared_text_index, child_count, name_len, role_desc_len, text_len, span_count; } KovaSceneNodeSnapshotC;
typedef struct KovaRenderPassOpC { uint32_t node_id, parent_id; uint8_t primitive, role, repaint_layer, visible; float border_width;
KovaUiRect world_bounds, clip_rect, local_bounds; KovaMountComposite world_transform; KovaMountPaint paint;
uint32_t font_token; float font_size; uint32_t text_len; const char* text_utf8;
const KovaMountTextSpanRun* spans; uint32_t span_count, pad0; } KovaRenderPassOpC; typedef struct KovaRenderPassBatchC {
const KovaRenderPassOpC* ops; uint32_t count, pad0; KovaUiRect viewport; } KovaRenderPassBatchC;
KovaScene* kova_scene_create(uint32_t flags); void kova_scene_destroy(KovaScene* scene); void kova_scene_clear(KovaScene* scene);
bool kova_scene_valid_rect_xywh(float x, float y, float w, float h); bool kova_scene_valid_viewport(float w, float h);
bool kova_scene_valid_composite(const KovaMountComposite* composite); bool kova_scene_valid_paint(const KovaMountPaint* paint);
int32_t kova_scene_dirty_tier_for_opcode(uint8_t opcode);
bool kova_scene_inverse_map_point(const KovaMountComposite* world, float x, float y, float* out_lx, float* out_ly);
int32_t kova_scene_apply_mount_batch(KovaScene* scene, const uint8_t* bytes, size_t len, KovaSceneApplyStatsC* out_stats);
void kova_scene_set_global_editing(KovaScene* scene, bool editing);
bool kova_scene_set_node_editing(KovaScene* scene, uint32_t node_id, bool focused, bool composing);
bool kova_scene_is_node_editing(const KovaScene* scene, uint32_t node_id); uint32_t kova_scene_deferred_text_count(const KovaScene* scene);
uint32_t kova_scene_flush_deferred_text(KovaScene* scene); uint32_t kova_scene_node_count(const KovaScene* scene);
uint32_t kova_scene_root(const KovaScene* scene); uint32_t kova_scene_roots(const KovaScene* scene, uint32_t* out_ids, uint32_t cap);
bool kova_scene_contains(const KovaScene* scene, uint32_t node_id);
bool kova_scene_get_node(const KovaScene* scene, uint32_t node_id, KovaSceneNodeSnapshotC* out_node);
uint32_t kova_scene_children(const KovaScene* scene, uint32_t node_id, uint32_t* out_ids, uint32_t cap);
uint32_t kova_scene_paint_children(const KovaScene* scene, uint32_t node_id, uint32_t* out_ids, uint32_t cap);
uint32_t kova_scene_preorder(const KovaScene* scene, uint32_t* out_ids, uint32_t cap);
uint32_t kova_scene_retired_nodes(const KovaScene* scene, uint32_t* out_ids, uint32_t cap);
const char* kova_scene_node_name(const KovaScene* scene, uint32_t node_id, uint32_t* out_len);
const char* kova_scene_node_role_desc(const KovaScene* scene, uint32_t node_id, uint32_t* out_len);
const char* kova_scene_node_text(const KovaScene* scene, uint32_t node_id, uint32_t* out_len);
const KovaMountTextSpanRun* kova_scene_node_text_spans(const KovaScene* scene, uint32_t node_id, uint32_t* out_count);
bool kova_scene_set_scroll_offset(KovaScene* scene, uint32_t node_id, float scroll_x, float scroll_y);
bool kova_scene_set_node_composite_prop(KovaScene* scene, uint32_t node_id, uint32_t prop_kind, float value);
void kova_scene_mark_geometry_dirty(KovaScene* scene);
bool kova_scene_build_render_pass(KovaScene* scene, float vx, float vy, float vw, float vh, KovaRenderPassBatchC* out_batch);
bool kova_scene_find_pass_op(const KovaScene* scene, uint32_t node_id, KovaRenderPassOpC* out_op);
uint32_t kova_scene_hit_test(KovaScene* scene, float vx, float vy, float vw, float vh, float x, float y,
KovaRenderPassOpC* out_op, float* out_local_x, float* out_local_y);
bool kova_scene_step_spring_1d(float* inout_value, float* inout_velocity, float target,
float stiffness, float damping, float dt_sec, float epsilon);
bool kova_scene_configure_node_spring(KovaScene* scene, uint32_t node_id, float stiffness, float damping, float omega_rad_s);
uint32_t kova_scene_step_springs(KovaScene* scene, float dt_sec); bool kova_scene_springs_active(const KovaScene* scene);
bool kova_scene_focus(KovaScene* scene, uint32_t node_id); uint32_t kova_scene_focused_node(const KovaScene* scene);
uint32_t kova_scene_focus_ancestor(KovaScene* scene, uint32_t hit_node_id); uint32_t kova_scene_tab_step(KovaScene* scene, bool backward);
size_t kova_scene_accessibility_json(const KovaScene* scene, bool apple_ax_format, char* out_buf, size_t buf_cap);
size_t kova_scene_agent_snapshot_json(const KovaScene* scene, char* out_buf, size_t buf_cap);
size_t kova_scene_agent_query_json(const KovaScene* scene, const char* query_utf8, size_t query_len, char* out_buf, size_t buf_cap);
size_t kova_scene_agent_act_json(KovaScene* scene, const char* req_utf8, size_t req_len, char* out_buf, size_t buf_cap);
int64_t kova_ui_hatch_publish(uint64_t view_ptr, uint32_t kind); bool kova_ui_hatch_revoke(int64_t generation);
int64_t kova_ui_hatch_acquire(int64_t key, uint32_t kind); uint64_t kova_ui_hatch_resolve(int64_t lease, uint32_t kind);
void kova_ui_hatch_release(int64_t lease);
#ifdef __cplusplus
}
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>
namespace kova::view_backend { inline constexpr uint8_t BOUNDARY_RELAYOUT_RIGID = 1u << 0, BOUNDARY_REPAINT_LAYER = 1u << 1;
inline constexpr uint32_t kMaxViewDepth = 256;
enum class DirtyTier : uint8_t { DIRTY_COMPOSITE = 0, DIRTY_PAINT = 1, DIRTY_LAYOUT = 2, DIRTY_TREE = 3 };
enum class PrimitiveKind : uint8_t { View = 0, Text = 1, Image = 2, Scroll = 3, VirtualList = 4, Input = 5, Canvas = 6, Overlay = 7 };
enum class PropertyId : uint16_t { Opacity = 0, ScrollX = 1, ScrollY = 2, Text = 9 }; } namespace kova::ui {
using view_backend::BOUNDARY_RELAYOUT_RIGID; using view_backend::BOUNDARY_REPAINT_LAYER;
using view_backend::DirtyTier; using view_backend::PrimitiveKind; using view_backend::PropertyId; using Paint = KovaMountPaint;
enum class ScrollAxis : uint8_t { X = 0, Y = 1 };
enum class FontToken : uint32_t { Body = 0, Caption = 1, TitleMd = 2, TitleLg = 3, Mono = 4, TabularNums = 5 };
enum class AgentDecision : uint8_t { Deny = 0, Allow = 1, Cancel = 2 }; using AgentDeadline = std::chrono::steady_clock::time_point;
struct Viewport { float w = 0, h = 0; bool operator==(const Viewport&) const = default; };
struct Utf16Range { uint32_t start = 0, end = 0; bool operator==(const Utf16Range&) const = default; }; struct TextSelection {
uint32_t anchor = 0, focus = 0;
[[nodiscard]] Utf16Range range() const noexcept { return anchor <= focus ? Utf16Range{anchor, focus} : Utf16Range{focus, anchor}; } };
struct TextPoint { float x = 0, y = 0; }; struct TextInputClient {
std::function<void(std::optional<Utf16Range>, std::u16string_view)> replace_text;
std::function<void(std::optional<Utf16Range>, std::u16string_view, Utf16Range)> set_marked_text;
std::function<void()> unmark_text, insert_newline, delete_backward, delete_forward; std::function<TextSelection()> selection;
std::function<std::optional<Utf16Range>()> marked_range; std::function<std::u16string(Utf16Range)> text_for_range;
std::function<std::optional<Rect>(Utf16Range)> bounds_for_range; std::function<std::optional<uint32_t>(TextPoint)> character_index_at;
std::function<size_t()> document_length; [[nodiscard]] bool complete() const noexcept {
return replace_text && set_marked_text && unmark_text && insert_newline &&
delete_backward && delete_forward && selection && marked_range &&
text_for_range && bounds_for_range && character_index_at; }
[[nodiscard]] bool composing() const { return marked_range && marked_range().has_value(); }
[[nodiscard]] std::optional<Rect> caret_bounds() const { if (!selection || !bounds_for_range) { return std::nullopt; }
const auto f = selection().focus; return bounds_for_range({f, f}); } bool cancel_composition() const { if (!composing()) { return false; }
if (set_marked_text) { set_marked_text(std::nullopt, {}, {}); } return true; } };
struct VirtualAccessNode { std::string stable_key; Role role = Role::None; std::string label, value; AccessibilityMetadata metadata; Rect bounds_in_surface{}; };
struct ProjectedAccessNode { VirtualAccessNode descriptor; Rect bounds{}; }; struct GpuSurfaceDesc {
uint32_t pixel_width = 0, pixel_height = 0; float scale = 1.0f;
[[nodiscard]] static GpuSurfaceDesc from_logical(double width, double height, float scale) noexcept {
if (!std::isfinite(scale) || scale <= 0) { return {}; } const auto px = [scale](double v) -> uint32_t {
return (!std::isfinite(v) || v <= 0) ? 0u : static_cast<uint32_t>(std::min(std::ceil(v * scale), double(UINT32_MAX))); };
return {px(width), px(height), scale}; } friend bool operator==(const GpuSurfaceDesc&, const GpuSurfaceDesc&) = default; };
using GpuViewport = GpuSurfaceDesc; class GpuSurface { public: virtual ~GpuSurface() = default; };
struct GpuFrame { GpuViewport viewport; uint64_t sequence = 0; std::shared_ptr<const GpuSurface> surface; }; class GpuRenderer { public:
virtual ~GpuRenderer() = default; virtual void resize(GpuViewport viewport) noexcept = 0;
virtual std::shared_ptr<const GpuSurface> render(std::stop_token stop) noexcept = 0; virtual void shutdown() noexcept {} };
class GpuViewHost { public: explicit GpuViewHost(std::unique_ptr<GpuRenderer> renderer) {
if (!renderer) { throw std::invalid_argument("GpuViewHost requires a renderer"); }
worker_ = std::jthread([this, r = std::move(renderer)](std::stop_token stop) mutable { uint64_t seen = 0, seq = 0; Slot<GpuViewport> size{};
while (!stop.stop_requested()) { wake_.wait(seen, std::memory_order_acquire); if (stop.stop_requested()) { break; }
seen = wake_.load(std::memory_order_acquire); if (sizes_.take(size)) { r->resize(size.val); }
if (!size.val.pixel_width || !size.val.pixel_height || stop.stop_requested()) { continue; }
if (auto s = r->render(stop); s && !stop.stop_requested()) { frames_.publish({GpuFrame{size.val, ++seq, std::move(s)}, size.rev}); } }
r->shutdown(); r.reset(); }); } ~GpuViewHost() { shutdown(); }
GpuViewHost(const GpuViewHost&) = delete; GpuViewHost& operator=(const GpuViewHost&) = delete; void resize(GpuViewport vp) noexcept {
if (!std::isfinite(vp.scale) || vp.scale <= 0 || vp == req_.val || !worker_.joinable()) { return; }
req_ = {vp, req_.rev + 1}; sizes_.publish(req_); request_frame(); }
void request_frame() noexcept { wake_.fetch_add(1, std::memory_order_release); wake_.notify_one(); }
[[nodiscard]] std::optional<GpuFrame> take_frame() noexcept { Slot<GpuFrame> sub{};
if (!worker_.joinable() || !frames_.take(sub) || sub.rev != req_.rev) { return std::nullopt; } return std::move(sub.val); }
void shutdown() noexcept { if (!worker_.joinable()) { return; } worker_.request_stop(); request_frame(); worker_.join(); frames_.clear(); }
private: template <typename T> struct Slot { T val{}; uint64_t rev = 0; }; template <typename T> class Mailbox { public:
void publish(T v) noexcept { slots_[w_] = std::move(v); w_ = mid_.exchange(w_ | 4u, std::memory_order_acq_rel) & 3u; }
bool take(T& v) noexcept { if (!(mid_.load(std::memory_order_acquire) & 4u)) { return false; }
r_ = mid_.exchange(r_, std::memory_order_acq_rel) & 3u; v = std::move(slots_[r_]); return true; } void clear() noexcept { slots_ = {}; }
private: std::array<T, 3> slots_{}; std::atomic<unsigned> mid_{1}; unsigned w_ = 0, r_ = 2; };
std::atomic<uint64_t> wake_{0}; Mailbox<Slot<GpuViewport>> sizes_; Mailbox<Slot<GpuFrame>> frames_;
Slot<GpuViewport> req_{}; std::jthread worker_; }; enum class NativeViewKind : uint32_t { AppKit = 1, Win32 = 2, Gtk4 = 3, Html = 4 };
using AppKitView = std::integral_constant<NativeViewKind, NativeViewKind::AppKit>;
using Win32View = std::integral_constant<NativeViewKind, NativeViewKind::Win32>;
using Gtk4View = std::integral_constant<NativeViewKind, NativeViewKind::Gtk4>;
using HtmlView = std::integral_constant<NativeViewKind, NativeViewKind::Html>; class HatchRegistry; template <typename T> class Hatch {
public: Hatch() = default; [[nodiscard]] int64_t key() const noexcept { return generation_; }
private: explicit Hatch(int64_t g) : generation_(g) {} int64_t generation_ = 0; friend class HatchRegistry; };
template <typename T> class HatchView { public: [[nodiscard]] uintptr_t raw() const noexcept;
private: explicit HatchView(int64_t lease) : lease_(lease) {} int64_t lease_ = 0; friend class HatchRegistry; }; class HatchRegistry {
public: HatchRegistry() = default; ~HatchRegistry() { clear(); }
HatchRegistry(const HatchRegistry&) = delete; HatchRegistry& operator=(const HatchRegistry&) = delete;
template <typename T> [[nodiscard]] Hatch<T> publish(uintptr_t sdk_view) {
if (!sdk_view || owner_ != std::this_thread::get_id()) { return {}; }
const int64_t g = kova_ui_hatch_publish(static_cast<uint64_t>(sdk_view), static_cast<uint32_t>(T::value));
if (g) { owned_.insert(g); thread_keys().insert(g); } return Hatch<T>(g); } template <typename T> bool revoke(Hatch<T> hatch) noexcept {
if (owner_ != std::this_thread::get_id() || !owned_.erase(hatch.key())) { return false; }
thread_keys().erase(hatch.key()); return kova_ui_hatch_revoke(hatch.key()); } void clear() noexcept {
for (const int64_t g : owned_) { thread_keys().erase(g); (void)kova_ui_hatch_revoke(g); } owned_.clear(); }
template <typename T, typename F> static bool with_view(Hatch<T> hatch, F&& visit) {
if (!thread_keys().contains(hatch.key())) { return false; }
const int64_t id = kova_ui_hatch_acquire(hatch.key(), static_cast<uint32_t>(T::value)); if (!id) { return false; }
thread_leases().insert(id); struct Guard { int64_t id; ~Guard() { thread_leases().erase(id); kova_ui_hatch_release(id); } } guard{id};
std::forward<F>(visit)(HatchView<T>(id)); return true; } private:
static std::unordered_set<int64_t>& thread_keys() { thread_local std::unordered_set<int64_t> s; return s; }
static std::unordered_set<int64_t>& thread_leases() { thread_local std::unordered_set<int64_t> s; return s; }
const std::thread::id owner_ = std::this_thread::get_id(); std::unordered_set<int64_t> owned_; template <typename T> friend class HatchView;
}; template <typename T> inline uintptr_t HatchView<T>::raw() const noexcept {
if (!HatchRegistry::thread_leases().contains(lease_)) { return 0; }
return static_cast<uintptr_t>(kova_ui_hatch_resolve(lease_, static_cast<uint32_t>(T::value))); } } namespace kova::ui_host {
struct HostRgba8 { uint8_t r, g, b, a; }; [[nodiscard]] constexpr HostRgba8 host_rgba8(uint32_t bits) noexcept {
return {uint8_t((bits >> 24) & 0xff), uint8_t((bits >> 16) & 0xff), uint8_t((bits >> 8) & 0xff), uint8_t(bits & 0xff)}; }
[[nodiscard]] inline std::string scene_read_json(const std::function<size_t(char*, size_t)>& fn) {
const size_t n = fn(nullptr, 0); std::string out(n, '\0'); if (n > 0) { (void)fn(out.data(), n + 1); } return out; } }
#endif
