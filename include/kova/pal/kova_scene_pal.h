#pragma once
#include "kova/pal/kova_mount_wire.h"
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
typedef struct KovaVirtualAxItemC {
uint32_t virtual_id; uint8_t role, heading_level; uint16_t flags; KovaUiRect local_bounds;
const char* stable_key_utf8; uint32_t stable_key_len, pad0;
const char* label_utf8; uint32_t label_len, pad1;
const char* value_utf8; uint32_t value_len, pad2;
} KovaVirtualAxItemC;
bool kova_scene_set_virtual_ax_subtree(KovaScene* scene, uint32_t host_node_id, const KovaVirtualAxItemC* items, uint32_t count);
uint32_t kova_scene_virtual_ax_children(const KovaScene* scene, uint32_t host_node_id, uint32_t* out_virtual_ids, uint32_t cap);
bool kova_scene_get_virtual_ax_item(const KovaScene* scene, uint32_t host_node_id, uint32_t virtual_id, KovaVirtualAxItemC* out_item);
uint64_t kova_scene_hit_test_virtual_ax(KovaScene* scene, float vx, float vy, float vw, float vh, float x, float y, float* out_local_x, float* out_local_y);
bool kova_scene_dispatch_virtual_ax_action(KovaScene* scene, uint64_t backend_node_id, const char* action_utf8, size_t action_len);
uint64_t kova_scene_last_virtual_ax_target(const KovaScene* scene);
#ifdef __cplusplus
}
#include <algorithm>
#include <bit>
#include <cstring>
#include <memory_resource>
#include <span>
#include <stdexcept>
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
using NodeId = uint32_t; inline constexpr NodeId kNoNode = 0; using Rect = KovaUiRect; using Composite = KovaMountComposite; using TextSpanRun = KovaMountTextSpanRun;
#ifndef KOVA_UI_ROLE_DEFINED
#define KOVA_UI_ROLE_DEFINED 1
enum class Role : uint8_t { None, Group, Heading, Text, Button, Link, Image, List, ListItem, Option, TextBox, Dialog, Status, Menu, MenuItem, TabList, Tab, TabPanel, Tree, TreeItem, Table, Row, Cell, ColumnHeader, Separator, Paragraph };
[[nodiscard]] inline constexpr bool valid_role(Role r) noexcept { return r <= Role::Paragraph; }
[[nodiscard]] inline constexpr std::string_view role_name(Role r) noexcept { constexpr std::string_view n[] = {"None","Group","Heading","Text","Button","Link","Image","List","ListItem","Option","TextBox","Dialog","Status","Menu","MenuItem","TabList","Tab","TabPanel","Tree","TreeItem","Table","Row","Cell","ColumnHeader","Separator","Paragraph"}; return n[valid_role(r) ? uint8_t(r) : 0]; }
[[nodiscard]] inline constexpr std::string_view aria_role(Role r) noexcept { constexpr std::string_view n[] = {"","group","heading","","button","link","img","list","listitem","option","textbox","dialog","status","menu","menuitem","tablist","tab","tabpanel","tree","treeitem","table","row","cell","columnheader","separator","paragraph"}; return n[valid_role(r) ? uint8_t(r) : 0]; }
struct AccessibilityMetadata { std::optional<uint8_t> heading_level; std::string role_description; };
inline void validate_accessibility(Role r, std::optional<uint8_t> lvl) { if (!valid_role(r)) throw std::invalid_argument("invalid accessibility role"); if (lvl && (r != Role::Heading || *lvl < 1 || *lvl > 6)) throw std::invalid_argument("heading level requires role Heading and a level from 1 to 6"); }
#endif
#ifndef KOVA_UI_RGBA8_DEFINED
#define KOVA_UI_RGBA8_DEFINED 1
struct Rgba8 { uint8_t r, g, b, a; };
constexpr Rgba8 rgba8_from_rrggbbaa(uint32_t b) noexcept { return {uint8_t((b>>24)&0xff), uint8_t((b>>16)&0xff), uint8_t((b>>8)&0xff), uint8_t(b&0xff)}; }
#endif
#ifndef KOVA_UI_PREPARED_TEXT_POD_DEFINED
#define KOVA_UI_PREPARED_TEXT_POD_DEFINED 1
enum class FontVariantNumeric : uint8_t { Normal, TabularNums }; enum class TextBackend : uint8_t { Deterministic, Native };
enum class PreparedTextFormat : uint8_t { Deterministic, CoreText, DirectWrite, Pango };
struct ShapedText { float w = 0, h = 0; size_t lines = 0; bool operator==(const ShapedText&) const = default; };
using TextMeasure = ShapedText (*)(std::string_view text, uint32_t font_token, float font_size, float width);
struct ShapedGlyph { uint32_t scalar; size_t byte_offset; uint8_t byte_length; float x, y, advance; bool operator==(const ShapedGlyph&) const = default; };
struct PreparedText { ShapedText bounds; float first_baseline = 0; PreparedTextFormat format = PreparedTextFormat::Deterministic; std::shared_ptr<const void> platform_runs; std::vector<ShapedGlyph> glyphs; };
using PreparedTextHandle = std::shared_ptr<const PreparedText>;
#endif
class VirtualAccessibilityScene;
enum class MountOpcode : uint8_t { CreateNode = KOVA_MOUNT_CREATE_NODE, RemoveNode = KOVA_MOUNT_REMOVE_NODE, MoveNode = KOVA_MOUNT_MOVE_NODE, SetComposite = KOVA_MOUNT_SET_COMPOSITE, SetPaint = KOVA_MOUNT_SET_PAINT, SetBounds = KOVA_MOUNT_SET_BOUNDS, SetText = KOVA_MOUNT_SET_TEXT, SetRepaintLayer = KOVA_MOUNT_SET_REPAINT_LAYER, SetName = KOVA_MOUNT_SET_NAME, SetTextSpans = KOVA_MOUNT_SET_TEXT_SPANS };
class MountBatch { public: MountBatch() = default;
explicit MountBatch(std::span<const std::byte> b, std::span<const PreparedTextHandle> p = {}, std::shared_ptr<VirtualAccessibilityScene> a = {}) : bytes_(b), prepared_(p), accessibility_(std::move(a)) {
const auto h = header(); if (h.magic != KOVA_MOUNT_MAGIC || h.version != KOVA_MOUNT_VERSION || h.reserved != 0 || h.byte_size != bytes_.size() || h.op_count > (bytes_.size() - sizeof(h)) / sizeof(KovaMountOp)) throw std::invalid_argument("invalid MountBatch header"); op_count_ = h.op_count; }
[[nodiscard]] KovaMountBatchHeader header() const { KovaMountBatchHeader v{}; if (bytes_.size() >= sizeof(v)) std::memcpy(&v, bytes_.data(), sizeof(v)); return v; }
[[nodiscard]] std::span<const std::byte> bytes() const noexcept { return bytes_; } [[nodiscard]] uint32_t size() const noexcept { return op_count_; }
[[nodiscard]] std::span<const PreparedTextHandle> prepared_texts() const noexcept { return prepared_; }
[[nodiscard]] const std::shared_ptr<VirtualAccessibilityScene>& virtual_accessibility() const noexcept { return accessibility_; }
[[nodiscard]] PreparedTextHandle prepared_text(const KovaMountText& t) const noexcept { return t.prepared_index > 0 && t.prepared_index <= prepared_.size() ? prepared_[t.prepared_index - 1] : PreparedTextHandle{}; }
[[nodiscard]] KovaMountOp op(uint32_t i) const { if (i >= size()) throw std::out_of_range("MountBatch op"); KovaMountOp v{}; std::memcpy(&v, bytes_.data() + sizeof(KovaMountBatchHeader) + size_t{i} * sizeof(v), sizeof(v)); return v; }
[[nodiscard]] std::string_view string(KovaMountString s) const { const size_t tbl = sizeof(KovaMountBatchHeader) + size_t{size()} * sizeof(KovaMountOp); if (bytes_.size() < tbl || s.end_offset > bytes_.size() - tbl || s.length > s.end_offset) throw std::out_of_range("MountBatch string"); return {reinterpret_cast<const char*>(bytes_.data() + bytes_.size() - s.end_offset), s.length}; }
[[nodiscard]] std::vector<KovaMountTextSpanRun> text_spans(KovaMountTextSpans s) const { if (!s.count) return {}; const size_t tbl = sizeof(KovaMountBatchHeader) + size_t{size()} * sizeof(KovaMountOp); if (bytes_.size() < tbl || s.end_offset > bytes_.size() - tbl || s.count > s.end_offset / sizeof(KovaMountTextSpanRun)) throw std::out_of_range("MountBatch spans"); std::vector<KovaMountTextSpanRun> o(s.count); std::memcpy(o.data(), bytes_.data() + bytes_.size() - s.end_offset, size_t{s.count} * sizeof(KovaMountTextSpanRun)); return o; }
private: std::span<const std::byte> bytes_; std::span<const PreparedTextHandle> prepared_; std::shared_ptr<VirtualAccessibilityScene> accessibility_; uint32_t op_count_ = 0; };
[[nodiscard]] inline AccessibilityMetadata mount_accessibility(const MountBatch& b, const KovaMountCreate& c) { const auto l = c.heading_level ? std::optional<uint8_t>{c.heading_level} : std::nullopt; validate_accessibility(static_cast<Role>(c.role), l); return {l, std::string(b.string(c.role_description))}; }
class OwnedMountBatch { public: explicit OwnedMountBatch(const MountBatch& b) : bytes_(b.bytes().begin(), b.bytes().end()), prepared_(b.prepared_texts().begin(), b.prepared_texts().end()), accessibility_(b.virtual_accessibility()) {}
[[nodiscard]] MountBatch view() const { return bytes_.empty() ? MountBatch{} : MountBatch{bytes_, prepared_, accessibility_}; }
private: std::vector<std::byte> bytes_; std::vector<PreparedTextHandle> prepared_; std::shared_ptr<VirtualAccessibilityScene> accessibility_; };
class FrameArena { public: explicit FrameArena(size_t cap = 4096, std::pmr::memory_resource* mem = std::pmr::get_default_resource()) : storage_(mem), prepared_(mem) { reserve(cap < front_ ? front_ : cap); reset(); }
void reserve(size_t cap) { if (cap <= storage_.size()) return; if (cap > UINT32_MAX) throw std::length_error("FrameArena cap"); if (front_ != sizeof(KovaMountBatchHeader) || back_ != storage_.size()) throw std::logic_error("active FrameArena"); storage_.resize(cap); back_ = storage_.size(); }
[[nodiscard]] size_t capacity() const noexcept { return storage_.size(); } void reset() noexcept { if (!sealed_size_) prepared_.clear(); front_ = sizeof(KovaMountBatchHeader); back_ = storage_.size(); }
[[nodiscard]] KovaMountString copy_string(std::string_view t) { if (t.empty()) return {}; req(t.size()); bw(); back_ -= t.size(); std::memcpy(storage_.data() + back_, t.data(), t.size()); return {uint32_t(storage_.size() - back_), uint32_t(t.size())}; }
[[nodiscard]] KovaMountTextSpans copy_text_spans(std::span<const KovaMountTextSpanRun> sp) { if (sp.empty()) return {}; const size_t nb = sp.size() * sizeof(KovaMountTextSpanRun); req(nb); bw(); back_ -= nb; std::memcpy(storage_.data() + back_, sp.data(), nb); return {uint32_t(storage_.size() - back_), uint32_t(sp.size())}; }
[[nodiscard]] uint32_t add_prepared_text(const PreparedTextHandle& p) { if (!p) return 0; bw(); prepared_.push_back(p); return uint32_t(prepared_.size()); }
void push(const KovaMountOp& op) { req(sizeof(op)); bw(); std::memcpy(storage_.data() + front_, &op, sizeof(op)); front_ += sizeof(op); }
[[nodiscard]] MountBatch seal() { bw(); const size_t st = storage_.size() - back_; std::memmove(storage_.data() + front_, storage_.data() + back_, st); const KovaMountBatchHeader h{KOVA_MOUNT_MAGIC, KOVA_MOUNT_VERSION, 0, uint32_t(front_ + st), uint32_t((front_ - sizeof(KovaMountBatchHeader)) / sizeof(KovaMountOp))}; std::memcpy(storage_.data(), &h, sizeof(h)); sealed_size_ = h.byte_size; reset(); return last_batch(); }
[[nodiscard]] MountBatch last_batch() const { return (sealed_size_ == 0 || front_ != sizeof(KovaMountBatchHeader) || back_ != storage_.size()) ? MountBatch{} : MountBatch{{storage_.data(), sealed_size_}, prepared_}; }
private: void bw() { if (sealed_size_) { prepared_.clear(); sealed_size_ = 0; } } void req(size_t n) const { if (n > back_ - front_) throw std::length_error("FrameArena exhausted"); }
std::pmr::vector<std::byte> storage_; std::pmr::vector<PreparedTextHandle> prepared_; size_t front_ = sizeof(KovaMountBatchHeader), back_ = 0; uint32_t sealed_size_ = 0; };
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
