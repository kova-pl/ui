#include "kova/ffi/kova_ui_os_caps.h"
#include "kova/ui_host/macos_host.hpp"
#include "kova/ui_host/apple_common.hpp"
#include "rtp2_decoder.hpp"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <cassert>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
namespace { using kova::ui::Utf16Range; std::optional<Utf16Range> text_range(NSRange r) { constexpr auto lim = std::numeric_limits<uint32_t>::max();
if (r.location == NSNotFound || r.location > lim || r.length > lim - r.location) { return {}; } return Utf16Range{static_cast<uint32_t>(r.location), static_cast<uint32_t>(NSMaxRange(r))}; }
NSRange ns_range(Utf16Range r) { return NSMakeRange(r.start, r.end - r.start); } std::u16string input_string(id v) { NSString* s = [v isKindOfClass:NSAttributedString.class] ? [v string] : v; std::u16string out(s.length, u'\0');
[s getCharacters:reinterpret_cast<unichar*>(out.data()) range:NSMakeRange(0, s.length)]; return out; } NSAttributedString* attributed_text(std::u16string_view t) {
NSString* s = [[NSString alloc] initWithCharacters:reinterpret_cast<const unichar*>(t.data()) length:t.size()]; return [[NSAttributedString alloc] initWithString:s];
} NSRect host_rect(NSView* root, kova::ui::Rect r) { const auto b = root.bounds; return NSMakeRect(NSMinX(b) + r.x, root.flipped ? NSMinY(b) + r.y : NSMaxY(b) - r.y - r.h, r.w, r.h); } }
@interface KovaFlippedView : NSView
@end
@implementation KovaFlippedView
- (BOOL)isFlipped { return YES; }
@end
@interface KovaTextInputView : KovaFlippedView<NSTextInputClient> {
@public
std::shared_ptr<const kova::ui::TextInputClient> client; __weak NSView* hostRoot; } - (BOOL)showTextDefinition:(kova::ui::Utf16Range)range;
@end
@implementation KovaTextInputView
- (BOOL)acceptsFirstResponder { return bool(client); } - (void)mouseDown:(NSEvent*)e { if (client) { [self.window makeFirstResponder:self]; } [super mouseDown:e]; } - (BOOL)resignFirstResponder {
if (const auto a = client; a && a->cancel_composition()) { [self.inputContext discardMarkedText]; } return [super resignFirstResponder]; }
- (void)keyDown:(NSEvent*)e { if (client) { [self interpretKeyEvents:@[e]]; } else { [super keyDown:e]; } } - (void)insertText:(id)v replacementRange:(NSRange)r {
if (const auto a = client; a && (r.location == NSNotFound || text_range(r))) { a->replace_text(text_range(r), input_string(v)); [self.inputContext invalidateCharacterCoordinates]; } }
- (void)setMarkedText:(id)v selectedRange:(NSRange)sel replacementRange:(NSRange)r { const auto a = client; if (!a || (r.location != NSNotFound && !text_range(r))) { return; } const auto t = input_string(v);
if (t.size() > std::numeric_limits<uint32_t>::max()) { return; } const auto end = static_cast<uint32_t>(t.size());
const auto loc = text_range(sel).value_or(kova::ui::Utf16Range{end, end}); a->set_marked_text(text_range(r), t, {std::min(loc.start, end), std::min(loc.end, end)}); [self.inputContext invalidateCharacterCoordinates]; }
- (void)unmarkText { if (const auto a = client; a && a->composing()) { a->unmark_text(); } [self.inputContext invalidateCharacterCoordinates]; } - (void)doCommandBySelector:(SEL)sel {
const auto a = client; if (!a) { return; } if (sel == @selector(insertNewline:)) { a->insert_newline(); }
else if (sel == @selector(deleteBackward:)) { a->delete_backward(); } else if (sel == @selector(deleteForward:)) { a->delete_forward(); }
else if (sel == @selector(cancelOperation:) && a->cancel_composition()) { [self.inputContext discardMarkedText]; } else { [self.nextResponder tryToPerform:sel with:self]; return; } [self.inputContext invalidateCharacterCoordinates]; }
- (NSRange)selectedRange { return client ? ns_range(client->selection().range()) : NSMakeRange(NSNotFound, 0); } - (NSRange)markedRange {
const auto m = client ? client->marked_range() : std::nullopt; return m && m->start < m->end ? ns_range(*m) : NSMakeRange(NSNotFound, 0); } - (BOOL)hasMarkedText { return self.markedRange.location != NSNotFound; }
- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText { return [NSArray array]; } - (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)r actualRange:(NSRangePointer)act {
const auto req = text_range(r); if (act) { *act = NSMakeRange(NSNotFound, 0); } if (!client || !req) { return nil; }
const auto t = client->text_for_range(*req); if (t.empty() && r.length != 0) { return nil; } if (act) { *act = NSMakeRange(r.location, t.size()); } return attributed_text(t); }
- (NSRect)firstRectForCharacterRange:(NSRange)r actualRange:(NSRangePointer)act {
const auto req = text_range(r); if (act) { *act = NSMakeRange(NSNotFound, 0); } const auto a = client; NSWindow* w = self.window; NSView* root = hostRoot;
if (!a || !req || !w || root.window != w) { return NSZeroRect; } const auto b = a->bounds_for_range(*req); if (!b || client != a || self.window != w) { return NSZeroRect; } if (act) { *act = r; }
return [w convertRectToScreen:[root convertRect:host_rect(root, *b) toView:nil]]; } - (NSUInteger)characterIndexForPoint:(NSPoint)pt {
const auto a = client; NSWindow* w = self.window; NSView* root = hostRoot; if (!a || !w || root.window != w) { return NSNotFound; }
const auto loc = [root convertPoint:[w convertPointFromScreen:pt] fromView:nil]; const auto b = root.bounds; const auto idx = a->character_index_at({static_cast<float>(loc.x - NSMinX(b)),
static_cast<float>(root.flipped ? loc.y - NSMinY(b) : NSMaxY(b) - loc.y)}); return idx && client == a && self.window == w ? static_cast<NSUInteger>(*idx) : NSNotFound; } - (BOOL)showTextDefinition:(kova::ui::Utf16Range)r {
const auto a = client; NSWindow* w = self.window; NSView* root = hostRoot; if (!a || !w || root.window != w || r.start >= r.end) { return NO; }
const auto t = a->text_for_range(r); if (t.empty() || client != a || self.window != w) { return NO; }
const auto rect = a->bounds_for_range(r); if (!rect || client != a || self.window != w) { return NO; } const auto anc = host_rect(root, *rect); const auto base = NSMakePoint(NSMinX(anc), root.flipped ? NSMaxY(anc) : NSMinY(anc));
[self showDefinitionForAttributedString:attributed_text(t) atPoint:[self convertPoint:base fromView:root]]; return YES; }
@end
@interface KovaPreparedLabel : NSTextField {
@public
std::vector<kova::ui::TextSpanRun> textSpans; uint32_t fontToken; CGFloat fontSize; NSPoint textOrigin; }
@end
@implementation KovaPreparedLabel
- (BOOL)isFlipped { return YES; } - (void)drawRect:(NSRect)dirtyRect { (void)dirtyRect; if (self.stringValue.length == 0) { return; } CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
CGSize sz = {std::max<CGFloat>(1, self.bounds.size.width - textOrigin.x), std::max<CGFloat>(1, self.bounds.size.height - textOrigin.y)}; CTFrameRef f = kova::ui_host::apple_common::create_styled_text_frame(
self.stringValue, fontToken, fontSize > 0 ? fontSize : 14, (self.textColor ?: NSColor.labelColor).CGColor, textSpans, sz); CGContextSaveGState(ctx); CGContextClipToRect(ctx, NSRectToCGRect(self.bounds));
CGContextSetTextMatrix(ctx, CGAffineTransformIdentity); CGContextTranslateCTM(ctx, textOrigin.x, textOrigin.y + sz.height); CGContextScaleCTM(ctx, 1, -1);
kova::ui_host::apple_common::draw_styled_text_frame(ctx, f, self.stringValue, textSpans); CGContextRestoreGState(ctx); CFRelease(f); }
@end
@interface KovaGpuSurfaceView : KovaFlippedView
@end
@implementation KovaGpuSurfaceView
- (NSView*)hitTest:(NSPoint)p { (void)p; return nil; }
@end
@interface KovaDisplayTarget : NSObject
@property (nonatomic, copy) void (^tick)(void);
- (void)displayTick:(id)sender;
@end
@implementation KovaDisplayTarget
- (void)displayTick:(id)s { (void)s; if (self.tick) { self.tick(); } }
@end
@interface KovaImageView : NSImageView
@end
@implementation KovaImageView
- (BOOL)isFlipped { return YES; }
@end
@interface KovaScrollView : NSScrollView
@end
@implementation KovaScrollView
- (BOOL)isFlipped { return YES; }
@end
@interface KovaBackdropView : NSVisualEffectView
@end
@implementation KovaBackdropView
- (NSView*)hitTest:(NSPoint)p { (void)p; return nil; }
@end
@interface KovaPanel : NSPanel
@property (nonatomic, assign) BOOL kovaNonActivating;
@end
@implementation KovaPanel
- (BOOL)canBecomeKeyWindow { return !self.kovaNonActivating && [super canBecomeKeyWindow]; } - (BOOL)canBecomeMainWindow { return NO; }
@end
@interface KovaConfirmationTarget : NSObject
@property (nonatomic, copy, nullable) void (^resolution)(BOOL approved);
- (void)approve:(id)sender; - (void)deny:(id)sender;
@end
@implementation KovaConfirmationTarget
- (void)approve:(id)s { (void)s; auto cb = self.resolution; self.resolution = nil; if (cb) { cb(YES); } } - (void)deny:(id)s { (void)s; auto cb = self.resolution; self.resolution = nil; if (cb) { cb(NO); } }
@end
@interface KovaMenuTarget : NSObject
@property (nonatomic, copy, nullable) void (^handler)(uint32_t actionId);
- (void)invokeMenuAction:(NSMenuItem*)sender;
@end
@implementation KovaMenuTarget
- (void)invokeMenuAction:(NSMenuItem*)s { if (self.handler && s.enabled) { self.handler(uint32_t(s.tag)); } }
@end
@interface KovaWindowDelegate : NSObject<NSWindowDelegate>
@property (nonatomic, copy, nullable) void (^onEvent)(uint8_t kind, CGFloat lw, CGFloat lh, CGFloat sc);
@end
@implementation KovaWindowDelegate
- (void)windowDidBecomeKey:(NSNotification*)n { (void)n; if (self.onEvent) self.onEvent(0, 0, 0, 1); }
- (void)windowDidResignKey:(NSNotification*)n { (void)n; if (self.onEvent) self.onEvent(1, 0, 0, 1); }
- (void)windowDidResize:(NSNotification*)n { NSWindow* w = n.object; if (self.onEvent && w) { const NSSize sz = w.contentView.bounds.size; self.onEvent(2, sz.width, sz.height, w.backingScaleFactor); } }
- (void)windowDidChangeBackingProperties:(NSNotification*)n { NSWindow* w = n.object; if (self.onEvent && w) { const NSSize sz = w.contentView.bounds.size; self.onEvent(2, sz.width, sz.height, w.backingScaleFactor); } }
- (BOOL)windowShouldClose:(NSWindow*)w { (void)w; if (self.onEvent) self.onEvent(4, 0, 0, 1); return NO; }
@end
namespace kova::ui_host { namespace { using apple_common::copy_string; using apple_common::utf8; using ui::NodeId; using ui::PrimitiveKind; using ui::Role; using ui::kNoNode; void require_main_thread() {
if (![NSThread isMainThread]) { throw std::logic_error("AppKit host requires the main thread"); } } struct LayerTx {
LayerTx() { [CATransaction begin]; [CATransaction setDisableActions:YES]; } ~LayerTx() { [CATransaction commit]; } }; NSColor* rgba(uint32_t col) {
constexpr CGFloat b = 1.0 / 255.0; const auto c = host_rgba8(col); return [NSColor colorWithSRGBRed:c.r * b green:c.g * b blue:c.b * b alpha:c.a * b]; }
NSView* make_view(PrimitiveKind kind) { switch (kind) { case PrimitiveKind::View: case PrimitiveKind::Canvas: return [[KovaTextInputView alloc] initWithFrame:NSZeroRect];
case PrimitiveKind::Overlay: return [[KovaFlippedView alloc] initWithFrame:NSZeroRect]; case PrimitiveKind::Text: { auto* l = [[KovaPreparedLabel alloc] initWithFrame:NSZeroRect];
l.bordered = NO; l.bezeled = NO; l.drawsBackground = NO; l.editable = NO; l.selectable = NO; return l; } case PrimitiveKind::Image: return [[KovaImageView alloc] initWithFrame:NSZeroRect];
case PrimitiveKind::Scroll: case PrimitiveKind::VirtualList: { auto* s = [[KovaScrollView alloc] initWithFrame:NSZeroRect];
s.drawsBackground = NO; s.scrollerStyle = NSScrollerStyleOverlay; s.hasVerticalScroller = YES; s.hasHorizontalScroller = YES; s.documentView = [[KovaFlippedView alloc] initWithFrame:NSZeroRect]; return s; } case PrimitiveKind::Input: {
auto* f = [[NSTextField alloc] initWithFrame:NSZeroRect]; f.bordered = NO; f.bezeled = NO; f.drawsBackground = NO;
f.editable = YES; f.selectable = YES; f.usesSingleLineMode = YES; return f; } } throw std::invalid_argument("unknown UI primitive"); }
NSVisualEffectMaterial backdrop_material(uint32_t b) { if (b == 1) { return NSVisualEffectMaterialHeaderView; } if (b == 2) { return NSVisualEffectMaterialSidebar; }
if (b == 3) { return NSVisualEffectMaterialHUDWindow; } throw std::invalid_argument("unknown macOS backdrop");
} struct MacGpuSurface final : ui::GpuSurface { explicit MacGpuSurface(IOSurfaceRef s) : surface(s) { CFRetain(surface); IOSurfaceIncrementUseCount(surface); }
~MacGpuSurface() override { IOSurfaceDecrementUseCount(surface); CFRelease(surface); } IOSurfaceRef const surface; }; struct GpuMount {
std::shared_ptr<ui::GpuViewHost> host; NSView* view = nil; std::shared_ptr<const ui::GpuSurface> presented;
~GpuMount() { [view removeFromSuperview]; view.layer.contents = nil; host->shutdown(); } bool present() { const NSSize sz = view.bounds.size;
const auto vp = ui::GpuViewport::from_logical(sz.width, sz.height, view.window ? view.window.backingScaleFactor : 1);
host->resize(vp); auto frame = host->take_frame(); if (!frame) { return false; } const auto* surf = dynamic_cast<const MacGpuSurface*>(frame->surface.get());
if (!surf || IOSurfaceGetWidth(surf->surface) != vp.pixel_width || IOSurfaceGetHeight(surf->surface) != vp.pixel_height) { return false; }
view.layer.contentsScale = vp.scale; view.layer.contents = (__bridge id)surf->surface; presented = std::move(frame->surface); return true; } }; struct NodeSlot {
NSView* view = nil; NSScrollView* scroll = nil; NSTextField* field = nil; NSVisualEffectView* backdrop = nil; NSString* text = @""; PrimitiveKind kind = PrimitiveKind::View; Role role = Role::None; uint32_t text_color = 0;
NSView* child_container() const { return scroll ? scroll.documentView : view; } void apply_composite(const KovaMountComposite& c, const KovaMountComposite& tgt) const { CALayer* l = view.layer;
l.transform = CATransform3DMakeAffineTransform(CGAffineTransformMake(c.a, c.b, c.c, c.d, c.tx, c.ty)); l.opacity = std::clamp(c.opacity, 0.0f, 1.0f);
if (role == Role::TabPanel) { view.hidden = l.opacity == 0; } if (NSClipView* clip = scroll.contentView) {
const NSPoint o = NSMakePoint(tgt.scroll_x, tgt.scroll_y); if (!NSEqualPoints(clip.bounds.origin, o)) { clip.boundsOrigin = o; } } } };
NSTextView* active_text_editor(NSWindow* w) { if (!w) { return nil; } NSResponder* r = w.firstResponder;
if ([r isKindOfClass:NSTextView.class]) { return (NSTextView*)r; } return [r isKindOfClass:NSTextField.class] ? (NSTextView*)((NSTextField*)r).currentEditor : nil;
} KovaTextInputView* text_input_view(NSResponder* r) { return [r isKindOfClass:KovaTextInputView.class] ? (KovaTextInputView*)r : nil; }
bool slot_is_editing(const NodeSlot& n) { return n.field && (n.field.currentEditor != nil || (n.view.window != nil && n.view.window.firstResponder == n.field)); } std::atomic<uint64_t> g_next_gen{0}; }
struct MacOsNativeHost::WakeControl {
  mutable std::mutex mu; bool alive = true; State* state = nullptr; bool win_open = false; uint64_t live_gen = 0; bool wake_queued = false; uint64_t stale_wakes = 0; std::deque<MacOsDesktopEvent> ev_q;
  struct Registry { std::mutex mu; std::unordered_map<uintptr_t, std::shared_ptr<WakeControl>> hosts; };
  static Registry& registry() noexcept { static auto* r = new Registry(); return *r; }
  static void register_host(const MacOsNativeHost* h, std::shared_ptr<WakeControl> c) { auto& r = registry(); std::lock_guard lk(r.mu); r.hosts[reinterpret_cast<uintptr_t>(h)] = std::move(c); }
  static std::shared_ptr<WakeControl> unregister_host(const MacOsNativeHost* h) noexcept { auto& r = registry(); std::lock_guard lk(r.mu); auto it = r.hosts.find(reinterpret_cast<uintptr_t>(h)); if (it == r.hosts.end()) return nullptr; auto out = std::move(it->second); r.hosts.erase(it); return out; }
  static std::shared_ptr<WakeControl> lookup(const MacOsNativeHost* h) noexcept { if (!h) return nullptr; auto& r = registry(); std::lock_guard lk(r.mu); auto it = r.hosts.find(reinterpret_cast<uintptr_t>(h)); return it == r.hosts.end() ? nullptr : it->second; }
  void push_ev_locked(MacOsDesktopEvent e) { if (!alive || !win_open) { ++stale_wakes; return; } if (e.generation && e.generation != live_gen) { ++stale_wakes; return; } e.generation = live_gen; if (e.kind == MacOsEventKind::Resize && !ev_q.empty() && ev_q.back().kind == MacOsEventKind::Resize) { ev_q.back() = e; return; } if (ev_q.size() < 256) ev_q.push_back(e); }
  static bool wake_ctrl(const std::shared_ptr<WakeControl>& ctrl, uint64_t exp) noexcept {
    if (!ctrl) return false; CFRunLoopRef rl = CFRunLoopGetMain(); if (!rl) return false; uint64_t cur = 0;
    { std::lock_guard lk(ctrl->mu); if (!ctrl->alive || !ctrl->state) return false; if (!ctrl->win_open) { ++ctrl->stale_wakes; return false; } cur = ctrl->live_gen; if (exp && exp != cur) { ++ctrl->stale_wakes; return false; } if (ctrl->wake_queued) return true; ctrl->wake_queued = true; }
    std::weak_ptr<WakeControl> weak_ctrl = ctrl;
    CFRunLoopPerformBlock(rl, kCFRunLoopCommonModes, ^{ auto locked = weak_ctrl.lock(); if (!locked) return; std::lock_guard lk(locked->mu); if (!locked->alive || !locked->state) return; if (locked->live_gen != cur || !locked->win_open) { ++locked->stale_wakes; return; } locked->wake_queued = false; locked->push_ev_locked({MacOsEventKind::Wake, cur}); });
    CFRunLoopWakeUp(rl); return true; }
};
struct MacOsNativeHost::State { MacOsHostOptions options; KovaScene* scene = nullptr; NodeSlot root;
std::unordered_map<NodeId, NodeSlot> views; ui::HatchRegistry hatches; std::unordered_map<NodeId, ui::Hatch<ui::AppKitView>> hatch_keys;
std::unordered_map<NodeId, std::unique_ptr<GpuMount>> gpu_mounts; CADisplayLink* display_link = nil; NSTimer* display_timer = nil; bool human_editing = false;
KovaPanel* panel = nil; bool panel_non_activating = true; NSWindow* std_win = nil; KovaWindowDelegate* win_del = nil; NSMenu* app_menu = nil; KovaMenuTarget* menu_tgt = nil; std::vector<MacOsMenuItem> menu_items;
KovaPanel* confirmation_panel = nil; KovaConfirmationTarget* confirmation_target = nil; std::function<void(bool)> confirmation_resolution; std::string confirmation_text;
explicit State(MacOsHostOptions opts) : options(std::move(opts)), scene(kova_scene_create(KOVA_SCENE_FLAG_NONE)) {} ~State() { if (scene) { kova_scene_destroy(scene); } } NodeSlot& get(NodeId id) { if (id == kNoNode) { return root; }
auto it = views.find(id); if (it == views.end()) { throw std::out_of_range("unknown macOS host node"); } return it->second; } void update_display_link(MacOsNativeHost* host) { if (gpu_mounts.empty()) {
[display_link invalidate]; [display_timer invalidate]; display_link = nil; display_timer = nil; } else if (!display_link && !display_timer) {
KovaDisplayTarget* t = [KovaDisplayTarget new]; t.tick = ^{ host->present_gpu_frames(); }; if (@available(macOS 14.0, *)) { display_link = [root.view displayLinkWithTarget:t selector:@selector(displayTick:)];
[display_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes]; } else { display_timer = [NSTimer timerWithTimeInterval:1.0 / 60 target:t selector:@selector(displayTick:) userInfo:nil repeats:YES];
[NSRunLoop.mainRunLoop addTimer:display_timer forMode:NSRunLoopCommonModes]; } } } NSWindow* human_window() const { if (NSWindow* w = [NSApp keyWindow]; w && w != confirmation_panel) { return w; }
if (NSWindow* w = root.view.window; w && w != panel && w != confirmation_panel) { return w; } if (NSWindow* w = [NSApp mainWindow]; w && w != confirmation_panel) { return w; } for (NSWindow* c in [NSApp windows]) {
if (c == panel || c == confirmation_panel) { continue; } NSResponder* r = c.firstResponder; if ([r isKindOfClass:NSTextView.class]) { return c; } if (auto* v = text_input_view(r); v && v->client) { return c; }
if ([r isKindOfClass:NSTextField.class] && (((NSTextField*)r).editable || ((NSTextField*)r).currentEditor != nil)) { return c; } }
return root.view.window == confirmation_panel ? nil : root.view.window; } void refresh_text_input_geometry() const {
if (auto* v = text_input_view(human_window().firstResponder); v && v->client) { [v.inputContext invalidateCharacterCoordinates]; } } void sync_editing_flags() {
kova_scene_set_global_editing(scene, false); for (const auto& [id, s] : views) { if (s.kind == PrimitiveKind::Input) { (void)kova_scene_set_node_editing(scene, id, slot_is_editing(s), false); } } }
void sync_node_text(NodeId id, NodeSlot& slot, const KovaSceneNodeSnapshotC& snap) { uint32_t len = 0; const char* raw = kova_scene_node_text(scene, id, &len);
NSString* str = copy_string(raw ? std::string_view{raw, len} : std::string_view{});
const uint32_t tok = snap.font_token | (snap.tabular_nums ? apple_common::tabular_nums : 0); const float fsz = snap.font_size > 0 ? snap.font_size : 14.0f;
if (slot.kind == PrimitiveKind::Text) { auto* l = (KovaPreparedLabel*)slot.field; l.stringValue = str;
l->textOrigin = NSMakePoint(snap.text_origin_x, snap.text_origin_y); l->fontToken = tok; l->fontSize = fsz; l.needsDisplay = YES; } else if (slot.field) {
NSFont* f = CFBridgingRelease(apple_common::create_font(tok, fsz)); if (![slot.field.font isEqual:f]) { slot.field.font = f; }
if (![slot.field.stringValue isEqualToString:str]) { slot.field.stringValue = str; } } else { slot.text = str; } } void sync_virtual_ax(NodeId id, NodeSlot& s) const {
const uint32_t vc = kova_scene_virtual_ax_children(scene, id, nullptr, 0); if (!vc) { s.view.accessibilityChildren = nil; return; }
std::vector<uint32_t> vids(vc); (void)kova_scene_virtual_ax_children(scene, id, vids.data(), vc); NSMutableArray* els = [NSMutableArray arrayWithCapacity:vc];
for (uint32_t vid : vids) { KovaVirtualAxItemC vi{}; if (!kova_scene_get_virtual_ax_item(scene, id, vid, &vi)) continue;
NSAccessibilityElement* el = [NSAccessibilityElement new]; const auto rn = apple_common::accessibility_role(static_cast<Role>(vi.role));
el.accessibilityRole = rn.empty() ? NSAccessibilityGroupRole : copy_string(rn); el.accessibilityParent = s.view;
el.accessibilityIdentifier = copy_string({vi.stable_key_utf8, vi.stable_key_len}); el.accessibilityLabel = copy_string({vi.label_utf8, vi.label_len});
if (vi.value_len) el.accessibilityValue = copy_string({vi.value_utf8, vi.value_len}); el.accessibilityEnabled = (vi.flags & 8) == 0; el.accessibilitySelected = (vi.flags & 4) != 0;
el.accessibilityFrameInParentSpace = NSMakeRect(vi.local_bounds.x, vi.local_bounds.y, vi.local_bounds.w, vi.local_bounds.h); [els addObject:el];
if (vi.flags & 2) NSAccessibilityPostNotification(el, NSAccessibilityFocusedUIElementChangedNotification); }
s.view.accessibilityChildren = els; } void sync_parent(NodeId pid) { if (pid != kNoNode && !views.contains(pid)) { return; } auto& p = get(pid); const uint32_t n = kova_scene_paint_children(scene, pid, nullptr, 0);
std::vector<uint32_t> ord(n); if (n > 0) { (void)kova_scene_paint_children(scene, pid, ord.data(), n); } NSView* cont = p.child_container();
for (uint32_t cid : ord) { if (auto it = views.find(cid); it != views.end()) { [cont addSubview:it->second.view positioned:NSWindowAbove relativeTo:nil];
KovaSceneNodeSnapshotC sn{}; if (kova_scene_get_node(scene, cid, &sn)) { it->second.apply_composite(sn.presented_composite, sn.target_composite); } } } if (p.scroll) { NSSize sz = p.scroll.contentSize;
for (uint32_t cid : ord) { if (auto it = views.find(cid); it != views.end()) { const NSRect f = it->second.view.frame; sz.width = std::max(sz.width, NSMaxX(f)); sz.height = std::max(sz.height, NSMaxY(f)); } }
if (!NSEqualSizes(cont.frame.size, sz)) { [cont setFrameSize:sz]; } KovaSceneNodeSnapshotC ps{};
if (kova_scene_get_node(scene, pid, &ps)) { p.apply_composite(ps.presented_composite, ps.target_composite); } } } void flush_deferred_text() {
sync_editing_flags(); if (kova_scene_deferred_text_count(scene) == 0 || kova_scene_flush_deferred_text(scene) == 0) { return; } @autoreleasepool {
const LayerTx tx; for (auto& [id, s] : views) { if (s.kind == PrimitiveKind::Input && !kova_scene_is_node_editing(scene, id)) {
KovaSceneNodeSnapshotC sn{}; if (kova_scene_get_node(scene, id, &sn)) { sync_node_text(id, s, sn); } } } } } }; MacOsNativeHost::MacOsNativeHost(MacOsHostOptions options) { require_main_thread();
    kova_os_caps_init_macos();
 [NSApplication sharedApplication];
[NSApp setActivationPolicy:options.activation_policy == MacOsActivationPolicy::Accessory ? NSApplicationActivationPolicyAccessory
: (options.activation_policy == MacOsActivationPolicy::Prohibited ? NSApplicationActivationPolicyProhibited : NSApplicationActivationPolicyRegular)];
state_ = std::make_unique<State>(std::move(options)); state_->root.view = [[KovaFlippedView alloc] initWithFrame:NSZeroRect]; state_->root.view.wantsLayer = YES;
wake_ctrl_ = std::make_shared<WakeControl>(); wake_ctrl_->state = state_.get(); WakeControl::register_host(this, wake_ctrl_); }
MacOsNativeHost::~MacOsNativeHost() { assert([NSThread isMainThread]); auto ctrl = WakeControl::unregister_host(this); if (!ctrl) ctrl = wake_ctrl_;
  if (ctrl) { std::lock_guard lk(ctrl->mu); ctrl->alive = false; ctrl->win_open = false; ctrl->wake_queued = false; ctrl->state = nullptr; ctrl->ev_q.clear(); }
  if (state_) { state_->hatches.clear(); state_->gpu_mounts.clear(); state_->update_display_link(this);
    if (state_->confirmation_panel) { if (state_->confirmation_target) { state_->confirmation_target.resolution = nil; } state_->confirmation_panel.delegate = nil; [state_->confirmation_panel orderOut:nil]; state_->confirmation_panel = nil; } state_->confirmation_target = nil;
    if (state_->menu_tgt) { state_->menu_tgt.handler = nil; } if (state_->app_menu) { for (NSMenuItem* mi in state_->app_menu.itemArray) { mi.target = nil; mi.action = nil; } [state_->app_menu removeAllItems]; state_->app_menu = nil; } state_->menu_tgt = nil;
    if (state_->std_win) { close_window(); } if (state_->win_del) { state_->win_del.onEvent = nil; state_->win_del = nil; }
    if (state_->panel) { state_->panel.delegate = nil; [state_->panel orderOut:nil]; if (state_->root.view.superview == state_->panel.contentView) { [state_->root.view removeFromSuperview]; } state_->panel = nil; }
    for (auto& [id, s] : state_->views) { if (auto* v = text_input_view(s.view)) { v->client.reset(); } [s.view removeFromSuperview]; } [state_->root.view removeFromSuperview]; state_.reset(); } }
const MacOsHostOptions& MacOsNativeHost::options() const noexcept { return state_->options; }
void MacOsNativeHost::attach_to_view(void* parent_view) { require_main_thread(); NSView* p = (__bridge NSView*)parent_view; NSView* v = state_->root.view;
if (p == v || (p && [p isDescendantOf:v])) { throw std::invalid_argument("cannot embed an AppKit host in its own view tree"); } if (p != v.superview) { { const LayerTx tx; [v removeFromSuperview];
if (p) { v.frame = p.bounds; v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable; [p addSubview:v]; [p layoutSubtreeIfNeeded]; } } [CATransaction flush]; } const LayerTx tx; for (auto& [id, s] : state_->views) {
KovaSceneNodeSnapshotC sn{}; if (kova_scene_get_node(state_->scene, id, &sn)) { s.apply_composite(sn.presented_composite, sn.target_composite); state_->sync_virtual_ax(id, s); } }
state_->refresh_text_input_geometry(); } void MacOsNativeHost::apply(ui::MountBatch batch) {
require_main_thread(); state_->flush_deferred_text(); state_->sync_editing_flags(); for (uint32_t i = 0; i < batch.size(); ++i) { const auto op = batch.op(i);
if (op.opcode == KOVA_MOUNT_CREATE_NODE) { (void)ui::mount_accessibility(batch, op.payload.create); }
else if (op.opcode == KOVA_MOUNT_SET_PAINT && op.payload.paint.backdrop != 0) { (void)backdrop_material(op.payload.paint.backdrop); } } KovaSceneApplyStatsC stats{};
if (kova_scene_apply_mount_batch(state_->scene, reinterpret_cast<const uint8_t*>(batch.bytes().data()), batch.bytes().size(), &stats) != KOVA_SCENE_OK) { throw std::invalid_argument("invalid MountBatch"); } @autoreleasepool {
const LayerTx tx; const uint32_t rn = kova_scene_retired_nodes(state_->scene, nullptr, 0); if (rn > 0) { std::vector<uint32_t> ret(rn); (void)kova_scene_retired_nodes(state_->scene, ret.data(), rn); for (uint32_t rid : ret) {
if (auto it = state_->views.find(rid); it != state_->views.end()) { if (auto* v = text_input_view(it->second.view)) { v->client.reset(); } [it->second.view removeFromSuperview]; state_->views.erase(it); } state_->gpu_mounts.erase(rid);
if (auto h = state_->hatch_keys.find(rid); h != state_->hatch_keys.end()) { state_->hatches.revoke(h->second); state_->hatch_keys.erase(h); } }
state_->update_display_link(this); } std::unordered_set<NodeId> tparents, tnodes; for (uint32_t i = 0; i < batch.size(); ++i) { const auto op = batch.op(i); if (!kova_scene_contains(state_->scene, op.node_id)) { continue; }
tnodes.insert(op.node_id); KovaSceneNodeSnapshotC sn{}; if (!kova_scene_get_node(state_->scene, op.node_id, &sn)) { continue; }
if (op.opcode == KOVA_MOUNT_CREATE_NODE || op.opcode == KOVA_MOUNT_MOVE_NODE || op.opcode == KOVA_MOUNT_SET_BOUNDS) { tparents.insert(sn.parent);
if (sn.primitive == uint8_t(PrimitiveKind::Scroll) || sn.primitive == uint8_t(PrimitiveKind::VirtualList)) { tparents.insert(op.node_id); } }
if (!state_->views.contains(op.node_id)) { NodeSlot s; s.kind = static_cast<PrimitiveKind>(sn.primitive); s.role = static_cast<Role>(sn.role);
s.view = make_view(s.kind); if (auto* tv = text_input_view(s.view)) { tv->hostRoot = state_->root.view; } s.view.autoresizingMask = NSViewNotSizable; s.view.wantsLayer = YES;
if (s.kind == PrimitiveKind::Scroll || s.kind == PrimitiveKind::VirtualList) { s.scroll = (NSScrollView*)s.view; } if (s.kind == PrimitiveKind::Text || s.kind == PrimitiveKind::Input) { s.field = (NSTextField*)s.view; }
const auto rn_str = apple_common::accessibility_role(s.role); s.view.accessibilityElement = !rn_str.empty(); s.view.accessibilityRole = rn_str.empty() ? nil : copy_string(rn_str);
if (s.role == Role::Dialog) { s.view.accessibilitySubrole = NSAccessibilityDialogSubrole; } if (sn.heading_level) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
[s.view accessibilitySetOverrideValue:@(sn.heading_level) forAttribute:@"AXHeadingLevel"];
#pragma clang diagnostic pop
} uint32_t rlen = 0; const char* rd = kova_scene_node_role_desc(state_->scene, op.node_id, &rlen); if (rd && rlen > 0) { s.view.accessibilityRoleDescription = copy_string({rd, rlen}); } state_->views.emplace(op.node_id, std::move(s));
} } if (rn > 0) { tparents.insert(kNoNode); for (const auto& [id, s] : state_->views) { if (s.scroll) { tparents.insert(id); } } } for (NodeId id : tnodes) {
auto& s = state_->views.at(id); KovaSceneNodeSnapshotC sn{}; if (!kova_scene_get_node(state_->scene, id, &sn)) { continue; } uint32_t nl = 0; const char* nm = kova_scene_node_name(state_->scene, id, &nl);
s.view.accessibilityLabel = copy_string(nm ? std::string_view{nm, nl} : std::string_view{}); const auto pol = sn.repaint_layer ? NSViewLayerContentsRedrawOnSetNeedsDisplay : NSViewLayerContentsRedrawDuringViewResize;
if (s.view.layerContentsRedrawPolicy != pol) { s.view.layerContentsRedrawPolicy = pol; s.view.needsDisplay = YES; }
const NSRect fr = NSMakeRect(sn.bounds.x, sn.bounds.y, sn.bounds.w, sn.bounds.h); if (!NSEqualRects(s.view.frame, fr)) { const bool rsz = !NSEqualSizes(s.view.frame.size, fr.size); s.view.frame = fr;
if (rsz && pol == NSViewLayerContentsRedrawOnSetNeedsDisplay) { s.view.needsDisplay = YES; } } s.view.layer.borderWidth = sn.border_width; if (sn.paint.backdrop != 0) { const auto mat = backdrop_material(sn.paint.backdrop);
if (!s.backdrop) { s.backdrop = [[KovaBackdropView alloc] initWithFrame:s.view.bounds]; s.backdrop.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
s.backdrop.blendingMode = NSVisualEffectBlendingModeWithinWindow; s.backdrop.accessibilityElement = NO; [s.view addSubview:s.backdrop positioned:NSWindowBelow relativeTo:nil]; } s.backdrop.material = mat;
} else if (s.backdrop) { [s.backdrop removeFromSuperview]; s.backdrop = nil; } CALayer* l = s.view.layer; l.backgroundColor = rgba(sn.paint.bg).CGColor;
l.borderColor = rgba(sn.paint.border_color).CGColor; l.cornerRadius = std::max(0.0f, sn.paint.radius); static constexpr float sop[] = {0, 0.16f, 0.22f, 0.28f}; static constexpr CGFloat sr[] = {0, 2, 5, 10}, so[] = {0, 1, 3, 6};
const auto sh = sn.paint.shadow < 4 ? sn.paint.shadow : 0; l.shadowOpacity = sop[sh]; l.shadowRadius = sr[sh]; l.shadowOffset = CGSizeMake(0, so[sh]); if (s.field && s.text_color != sn.paint.color) {
s.field.textColor = sn.paint.color ? rgba(sn.paint.color) : NSColor.labelColor; s.text_color = sn.paint.color; }
if (!(s.kind == PrimitiveKind::Input && kova_scene_is_node_editing(state_->scene, id))) { state_->sync_node_text(id, s, sn); }
if (s.kind == PrimitiveKind::Text) { uint32_t sc = 0; const auto* sp = kova_scene_node_text_spans(state_->scene, id, &sc); auto* lbl = (KovaPreparedLabel*)s.field; lbl->textSpans.assign(sp, sp + sc); lbl.needsDisplay = YES; }
s.apply_composite(sn.presented_composite, sn.target_composite); } for (NodeId pid : tparents) { state_->sync_parent(pid); } }
state_->refresh_text_input_geometry(); } bool MacOsNativeHost::bind_text_input(NodeId id, std::shared_ptr<const ui::TextInputClient> client) {
require_main_thread(); const auto it = state_->views.find(id); if (it == state_->views.end() || (client && !client->complete())) { return false; }
auto* v = text_input_view(it->second.view); if (!v) { return false; } if (v->client == client) { return true; } if (v->client && v->client->cancel_composition()) { [v.inputContext discardMarkedText]; } v->client = std::move(client);
if (!v->client && v.window.firstResponder == v) { [v.window makeFirstResponder:nil]; } state_->refresh_text_input_geometry(); return true;
} bool MacOsNativeHost::focus_text_input(NodeId id) { require_main_thread(); auto* v = text_input_view((__bridge NSView*)native_view_of(id));
return v && v->client && [v.window makeFirstResponder:v]; } bool MacOsNativeHost::show_text_definition(NodeId id, ui::Utf16Range range) { require_main_thread();
KovaTextInputView* v __attribute__((objc_precise_lifetime)) = text_input_view((__bridge NSView*)native_view_of(id)); return [v showTextDefinition:range]; }
void MacOsNativeHost::set_human_editing(bool editing) noexcept { state_->human_editing = editing; } bool MacOsNativeHost::human_editing() const noexcept { return state_->human_editing; } bool MacOsNativeHost::is_human_editing() const {
require_main_thread(); if (state_->human_editing) { return true; } NSWindow* w = state_->human_window(); if (!w) { return false; } NSResponder* r = w.firstResponder;
if (auto* v = text_input_view(r)) { return v.hasMarkedText; } if ([r isKindOfClass:NSTextView.class]) { return YES; } if ([r isKindOfClass:NSTextField.class]) { return ((NSTextField*)r).editable; } return active_text_editor(w) != nil;
} bool MacOsNativeHost::has_marked_text() const { require_main_thread(); auto* w = state_->human_window();
if (auto* v = text_input_view(w.firstResponder)) { return v.hasMarkedText; } NSTextView* ed = active_text_editor(w); return ed != nil && ed.hasMarkedText;
} std::optional<ui::NodeId> MacOsNativeHost::focused_editing_node() const { require_main_thread(); NSWindow* w = state_->human_window(); if (!w) { return std::nullopt; }
NSResponder* r = w.firstResponder; if (auto* v = text_input_view(r); v && v->client) { for (const auto& [id, s] : state_->views) { if (s.view == v) { return id; } } }
NSText* ed = [r isKindOfClass:NSTextView.class] ? (NSTextView*)r : nil; if ([r isKindOfClass:NSTextField.class]) { ed = ((NSTextField*)r).currentEditor;
if (!ed && ((NSTextField*)r).editable) { for (const auto& [id, s] : state_->views) { if (s.field == r) { return id; } } } }
if (ed) { for (const auto& [id, s] : state_->views) { if (s.field && s.field.currentEditor == ed) { return id; } } } return std::nullopt;
} void MacOsNativeHost::end_human_editing() { state_->human_editing = false; flush_deferred_text(); } void MacOsNativeHost::flush_deferred_text() { require_main_thread(); state_->flush_deferred_text(); }
size_t MacOsNativeHost::deferred_text_updates() const noexcept { return kova_scene_deferred_text_count(state_->scene); } void* MacOsNativeHost::create_panel() {
require_main_thread(); if (state_->panel) { return (__bridge void*)state_->panel; } NSView* hp = state_->root.view.superview;
NSWindowStyleMask st = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable; if (state_->options.non_activating_panel) { st |= NSWindowStyleMaskNonactivatingPanel; }
KovaPanel* p = [[KovaPanel alloc] initWithContentRect:NSMakeRect(0, 0, state_->options.width, state_->options.height) styleMask:st backing:NSBackingStoreBuffered defer:NO];
p.kovaNonActivating = state_->options.non_activating_panel; p.title = copy_string(state_->options.title); p.level = NSFloatingWindowLevel; p.hidesOnDeactivate = NO; p.releasedWhenClosed = NO; p.becomesKeyOnlyIfNeeded = YES;
p.collectionBehavior |= NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorIgnoresCycle | NSWindowCollectionBehaviorTransient;
p.contentView = [[KovaFlippedView alloc] initWithFrame:NSMakeRect(0, 0, state_->options.width, state_->options.height)];
p.initialFirstResponder = nil; state_->panel = p; state_->panel_non_activating = state_->options.non_activating_panel; if (!hp) { attach_to_view((__bridge void*)p.contentView); } return (__bridge void*)p;
} void MacOsNativeHost::destroy_panel() { require_main_thread(); if (!state_->panel) { return; } state_->panel.delegate = nil; [state_->panel orderOut:nil];
if (state_->root.view.superview == state_->panel.contentView) { [state_->root.view removeFromSuperview]; } state_->panel = nil;
} void* MacOsNativeHost::native_panel() const { require_main_thread(); return (__bridge void*)state_->panel; } bool MacOsNativeHost::panel_created() const noexcept { return state_->panel != nil; }
bool MacOsNativeHost::panel_non_activating() const { require_main_thread(); return state_->panel ? state_->panel.kovaNonActivating : state_->panel_non_activating; }
bool MacOsNativeHost::panel_can_become_key_window() const { require_main_thread(); return state_->panel && [state_->panel canBecomeKeyWindow]; } void MacOsNativeHost::show_panel() { require_main_thread(); create_panel();
if (!state_->root.view.superview) { attach_to_view((__bridge void*)state_->panel.contentView); } [state_->panel orderFrontRegardless];
} void MacOsNativeHost::hide_panel() { require_main_thread(); if (state_->panel) { [state_->panel orderOut:nil]; } } bool MacOsNativeHost::panel_visible() const { require_main_thread(); return state_->panel && state_->panel.visible; }
void MacOsNativeHost::present_confirmation(std::string prompt, std::function<void(bool)> resolution) { require_main_thread(); @autoreleasepool { if (!state_->confirmation_panel) { constexpr CGFloat w = 440, h = 168;
KovaPanel* p = [[KovaPanel alloc] initWithContentRect:NSMakeRect(0, 0, w, h) styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskNonactivatingPanel
backing:NSBackingStoreBuffered defer:NO]; p.kovaNonActivating = YES; p.title = @"Kova agent confirmation"; p.level = NSFloatingWindowLevel; p.hidesOnDeactivate = NO; p.releasedWhenClosed = NO; p.becomesKeyOnlyIfNeeded = YES;
p.collectionBehavior |= NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorIgnoresCycle | NSWindowCollectionBehaviorTransient; NSView* c = [[KovaFlippedView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
NSTextField* lbl = [NSTextField labelWithString:@""]; lbl.frame = NSMakeRect(20, 86, w - 40, 54); lbl.lineBreakMode = NSLineBreakByWordWrapping; lbl.maximumNumberOfLines = 3;
lbl.accessibilityElement = YES; lbl.accessibilityRole = NSAccessibilityStaticTextRole; lbl.accessibilityLabel = @"Agent confirmation prompt"; [c addSubview:lbl]; KovaConfirmationTarget* t = [KovaConfirmationTarget new];
NSButton* deny = [NSButton buttonWithTitle:@"Deny" target:t action:@selector(deny:)]; deny.frame = NSMakeRect(w - 200, 30, 80, 32); deny.refusesFirstResponder = YES; deny.keyEquivalent = @""; [c addSubview:deny];
NSButton* allow = [NSButton buttonWithTitle:@"Allow" target:t action:@selector(approve:)]; allow.frame = NSMakeRect(w - 108, 30, 88, 32); allow.refusesFirstResponder = YES; allow.keyEquivalent = @""; [c addSubview:allow];
p.contentView = c; p.initialFirstResponder = nil; state_->confirmation_panel = p; state_->confirmation_target = t; } std::function<void(bool)> sup; if (state_->confirmation_target.resolution) {
sup = std::move(state_->confirmation_resolution); state_->confirmation_resolution = {}; state_->confirmation_target.resolution = nil; } state_->confirmation_text = std::move(prompt);
((NSTextField*)state_->confirmation_panel.contentView.subviews.firstObject).stringValue = copy_string(state_->confirmation_text);
state_->confirmation_resolution = std::move(resolution); __weak KovaPanel* p = state_->confirmation_panel; state_->confirmation_target.resolution = ^(BOOL ok) {
auto cb = std::move(state_->confirmation_resolution); state_->confirmation_resolution = {};
state_->confirmation_text.clear(); [p orderOut:nil]; if (cb) { cb(ok == YES); } }; [state_->confirmation_panel orderFrontRegardless]; if (sup) { sup(false); }
} } void MacOsNativeHost::resolve_confirmation(bool approved) { require_main_thread(); if (!state_->confirmation_target) { return; }
if (approved) { [state_->confirmation_target approve:nil]; } else { [state_->confirmation_target deny:nil]; } } void MacOsNativeHost::dismiss_confirmation() { resolve_confirmation(false); }
bool MacOsNativeHost::confirmation_visible() const { require_main_thread(); return state_->confirmation_panel && state_->confirmation_panel.visible; }
std::string MacOsNativeHost::confirmation_prompt() const { require_main_thread(); return state_->confirmation_text; }
void* MacOsNativeHost::native_confirmation_panel() const { require_main_thread(); return (__bridge void*)state_->confirmation_panel; }
bool MacOsNativeHost::confirmation_can_become_key_window() const { require_main_thread(); return state_->confirmation_panel && [state_->confirmation_panel canBecomeKeyWindow]; }
void MacOsNativeHost::set_spring(NodeId id, std::optional<Spring> spring) { require_main_thread(); auto& s = state_->get(id);
if (spring && (!std::isfinite(spring->angular_frequency) || spring->angular_frequency <= 0)) { throw std::invalid_argument("invalid UI spring frequency"); }
(void)kova_scene_configure_node_spring(state_->scene, id, 0, 0, spring ? spring->angular_frequency : 0); if (!spring) { const LayerTx tx; KovaSceneNodeSnapshotC sn{};
if (kova_scene_get_node(state_->scene, id, &sn)) { s.apply_composite(sn.presented_composite, sn.target_composite); } } }
bool MacOsNativeHost::step_animations(double dt_sec) { require_main_thread(); apple_common::CompositeSpring::validate_timestep(dt_sec);
if (dt_sec == 0 || !kova_scene_springs_active(state_->scene)) { return kova_scene_springs_active(state_->scene); }
const uint32_t rem = kova_scene_step_springs(state_->scene, static_cast<float>(dt_sec)); const LayerTx tx; for (const auto& [id, s] : state_->views) {
KovaSceneNodeSnapshotC sn{}; if (kova_scene_get_node(state_->scene, id, &sn)) { s.apply_composite(sn.presented_composite, sn.target_composite); } } state_->refresh_text_input_geometry(); return rem > 0; }
std::shared_ptr<const ui::GpuSurface> macos_gpu_surface(IOSurfaceRef surface) { return surface ? std::make_shared<MacGpuSurface>(surface) : nullptr; }
NSView* appkit_view(ui::HatchView<ui::AppKitView> view) noexcept { return (__bridge NSView*)reinterpret_cast<void*>(view.raw()); }
ui::Hatch<ui::AppKitView> MacOsNativeHost::hatch(NodeId id) { require_main_thread(); const auto& s = state_->get(id); auto& k = state_->hatch_keys[id];
if (!k.key()) { k = state_->hatches.publish<ui::AppKitView>(reinterpret_cast<uintptr_t>((__bridge void*)s.view)); } return k;
} void MacOsNativeHost::set_gpu_view(NodeId id, std::shared_ptr<ui::GpuViewHost> host) { require_main_thread(); auto& s = state_->get(id);
if (const auto ex = state_->gpu_mounts.find(id); ex != state_->gpu_mounts.end() && ex->second->host == host) { return; } if (host && std::ranges::any_of(state_->gpu_mounts, [&](const auto& e) { return e.second->host == host; })) {
throw std::invalid_argument("GpuViewHost is already mounted"); } state_->gpu_mounts.erase(id); if (host) { const LayerTx tx; auto m = std::make_unique<GpuMount>(); m->host = std::move(host);
m->view = [[KovaGpuSurfaceView alloc] initWithFrame:s.view.bounds]; m->view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
CALayer* l = [CALayer layer]; l.masksToBounds = YES; l.cornerRadius = s.view.layer.cornerRadius; m->view.layer = l; m->view.wantsLayer = YES;
[s.view addSubview:m->view positioned:s.backdrop ? NSWindowAbove : NSWindowBelow relativeTo:s.backdrop];
m->present(); state_->gpu_mounts.emplace(id, std::move(m)); } state_->update_display_link(this); } size_t MacOsNativeHost::present_gpu_frames() {
require_main_thread(); if (state_->gpu_mounts.empty()) { return 0; } const LayerTx tx; size_t n = 0;
for (auto& [id, m] : state_->gpu_mounts) { m->view.layer.cornerRadius = state_->get(id).view.layer.cornerRadius; n += m->present(); } return n;
} void* MacOsNativeHost::native_view() const { require_main_thread(); return (__bridge void*)state_->root.view; }
void* MacOsNativeHost::native_view_of(NodeId id) const { require_main_thread(); return (__bridge void*)state_->get(id).view; }
size_t MacOsNativeHost::node_count() const { require_main_thread(); return kova_scene_node_count(state_->scene); } ui::Rect MacOsNativeHost::bounds_of(NodeId id) const {
const auto r = ((__bridge NSView*)native_view_of(id)).frame; return {float(r.origin.x), float(r.origin.y), float(r.size.width), float(r.size.height)}; }
std::string MacOsNativeHost::text_of(NodeId id) const { require_main_thread(); const auto& s = state_->get(id); return utf8(s.field ? s.field.stringValue : s.text); }
bool MacOsNativeHost::layer_backed(NodeId id) const { return ((__bridge NSView*)native_view_of(id)).layer != nil; } std::string MacOsNativeHost::accessibility_role_of(NodeId id) const {
NSView* v = (__bridge NSView*)native_view_of(id); return v.isAccessibilityElement ? utf8(v.accessibilityRole) : std::string{}; } bool MacOsNativeHost::has_visual_effect_backdrop(NodeId id) const {
require_main_thread(); const auto& s = state_->get(id); return s.backdrop && s.backdrop.superview == s.view; } ui::NodeId MacOsNativeHost::hit_test(ui::Viewport vp, float x, float y) const {
require_main_thread(); return kova_scene_hit_test(state_->scene, 0, 0, vp.w, vp.h, x, y, nullptr, nullptr, nullptr); }
bool MacOsNativeHost::set_virtual_ax_subtree(NodeId id, std::span<const KovaVirtualAxItemC> items) { require_main_thread(); const bool ok = kova_scene_set_virtual_ax_subtree(state_->scene, id, items.data(), uint32_t(items.size())); if (ok && state_->views.contains(id)) state_->sync_virtual_ax(id, state_->views.at(id)); return ok; }
std::string MacOsNativeHost::accessibility_tree_json() const { require_main_thread(); return scene_read_json([this](char* b, size_t c) { return kova_scene_accessibility_json(state_->scene, true, b, c); }); }
std::string MacOsNativeHost::agent_snapshot() const { require_main_thread(); return scene_read_json([this](char* b, size_t c) { return kova_scene_agent_snapshot_json(state_->scene, b, c); }); }
std::string MacOsNativeHost::agent_query(std::string_view req) const {
require_main_thread(); return scene_read_json([this, req](char* b, size_t c) { return kova_scene_agent_query_json(state_->scene, req.data(), req.size(), b, c); }); }
std::string MacOsNativeHost::agent_act(std::string_view req) { require_main_thread(); kova_scene_set_global_editing(state_->scene, is_human_editing());
return scene_read_json([this, req](char* b, size_t c) { return kova_scene_agent_act_json(state_->scene, req.data(), req.size(), b, c); }); }
ui::ShapedText MacOsNativeHost::measure_text(std::string_view t, uint32_t tok, float sz, float w) { return apple_common::measure_text(t, tok, sz, w); } 
bool MacOsNativeHost::is_system_shortcut(uint32_t k, uint8_t m) noexcept { if (!(m & 8u)) return false; const uint8_t nm = m & ~16u;
if (nm == 8u && (k == 'q' || k == 'h' || k == 'm' || k == 9u || k == ' ' || k == '`')) return true;
if (nm == 12u && k == 'h') return true; if (nm == 10u && k == 'f') return true; if (nm == 9u && (k == '3' || k == '4' || k == '5')) return true; return false; }
void* MacOsNativeHost::create_window() { require_main_thread(); if (state_->std_win) return (__bridge void*)state_->std_win;
  const NSRect r = NSMakeRect(0, 0, std::max(1u, state_->options.width), std::max(1u, state_->options.height));
  NSWindow* w = [[NSWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable backing:NSBackingStoreBuffered defer:NO];
  w.releasedWhenClosed = NO; w.title = copy_string(state_->options.title); w.contentView = [[KovaFlippedView alloc] initWithFrame:r];
  uint64_t g = 0; { std::lock_guard lk(wake_ctrl_->mu); g = g_next_gen.fetch_add(1, std::memory_order_relaxed) + 1; wake_ctrl_->live_gen = g; wake_ctrl_->win_open = true; wake_ctrl_->wake_queued = false; wake_ctrl_->ev_q.clear(); }
  KovaWindowDelegate* d = [KovaWindowDelegate new]; std::weak_ptr<WakeControl> weak_ctrl = wake_ctrl_;
  d.onEvent = ^(uint8_t kind, CGFloat lw, CGFloat lh, CGFloat sc) { auto ctrl = weak_ctrl.lock(); if (!ctrl) return; NSWindow* win = nil;
    { std::lock_guard lk(ctrl->mu); if (!ctrl->alive || !ctrl->state) return; if (!ctrl->win_open || ctrl->live_gen != g) { ++ctrl->stale_wakes; return; } if (kind == 1) win = ctrl->state->std_win; }
    if (kind == 1) { if (auto* v = text_input_view(win.firstResponder); v && v->client && v->client->cancel_composition()) [v.inputContext discardMarkedText]; State* st_main = nullptr;
      { std::lock_guard lk(ctrl->mu); if (!ctrl->alive || !ctrl->state) return; if (!ctrl->win_open || ctrl->live_gen != g) { ++ctrl->stale_wakes; return; } st_main = ctrl->state; }
      st_main->human_editing = false; st_main->flush_deferred_text(); }
    const float fsc = sc > 0 ? float(sc) : 1.0f; const int32_t ilw = int32_t(std::lround(lw)), ilh = int32_t(std::lround(lh));
    std::lock_guard lk(ctrl->mu); if (!ctrl->alive || !ctrl->state) return; if (!ctrl->win_open || ctrl->live_gen != g) { ++ctrl->stale_wakes; return; }
    ctrl->push_ev_locked({static_cast<MacOsEventKind>(kind), g, ilw, ilh, uint32_t(std::max(0L, std::lround(lw * fsc))), uint32_t(std::max(0L, std::lround(lh * fsc))), 0, fsc}); };
  w.delegate = d; state_->win_del = d; state_->std_win = w; attach_to_view((__bridge void*)w.contentView); [w makeKeyAndOrderFront:nil]; return (__bridge void*)w; }
void MacOsNativeHost::close_window() { require_main_thread(); bool was_open = false;
  if (wake_ctrl_) { std::lock_guard lk(wake_ctrl_->mu); was_open = wake_ctrl_->win_open; if (was_open || state_->std_win) { wake_ctrl_->win_open = false; wake_ctrl_->live_gen = g_next_gen.fetch_add(1, std::memory_order_relaxed) + 1; wake_ctrl_->wake_queued = false; wake_ctrl_->ev_q.clear(); } }
  if (!was_open && !state_->std_win) return; if (state_->std_win) { state_->std_win.delegate = nil; } if (state_->win_del) { state_->win_del.onEvent = nil; state_->win_del = nil; }
  if (state_->std_win) { if (auto* v = text_input_view(state_->std_win.firstResponder); v && v->client && v->client->cancel_composition()) [v.inputContext discardMarkedText]; [state_->std_win orderOut:nil]; if (state_->root.view.superview == state_->std_win.contentView) [state_->root.view removeFromSuperview]; state_->std_win = nil; }
  state_->human_editing = false; state_->flush_deferred_text(); }
bool MacOsNativeHost::window_open() const noexcept { auto c = WakeControl::lookup(this); if (!c) return false; std::lock_guard lk(c->mu); return c->alive && c->win_open; }
uint64_t MacOsNativeHost::window_generation() const noexcept { auto c = WakeControl::lookup(this); if (!c) return 0; std::lock_guard lk(c->mu); return c->alive ? c->live_gen : 0; }
bool MacOsNativeHost::wake_async(uint64_t exp) noexcept { return WakeControl::wake_ctrl(WakeControl::lookup(this), exp); }
MacOsNativeHost::WakeHandle MacOsNativeHost::waker() const noexcept { WakeHandle h; h.ctrl_ = WakeControl::lookup(this); return h; }
bool MacOsNativeHost::WakeHandle::wake_async(uint64_t exp) const noexcept { return WakeControl::wake_ctrl(ctrl_.lock(), exp); }
bool MacOsNativeHost::WakeHandle::window_open() const noexcept { auto c = ctrl_.lock(); if (!c) return false; std::lock_guard lk(c->mu); return c->alive && c->win_open; }
uint64_t MacOsNativeHost::WakeHandle::window_generation() const noexcept { auto c = ctrl_.lock(); if (!c) return 0; std::lock_guard lk(c->mu); return c->alive ? c->live_gen : 0; }
uint64_t MacOsNativeHost::WakeHandle::stale_wake_drops() const noexcept { auto c = ctrl_.lock(); if (!c) return 0; std::lock_guard lk(c->mu); return c->stale_wakes; }
void MacOsNativeHost::set_menu_items(std::span<const MacOsMenuItem> items) { require_main_thread(); state_->menu_items.assign(items.begin(), items.end());
  if (!state_->menu_tgt) { state_->menu_tgt = [KovaMenuTarget new]; std::weak_ptr<WakeControl> weak_ctrl = wake_ctrl_; state_->menu_tgt.handler = ^(uint32_t aid) { auto ctrl = weak_ctrl.lock(); if (!ctrl) return; std::lock_guard lk(ctrl->mu); if (!ctrl->alive || !ctrl->state) return; ctrl->push_ev_locked({MacOsEventKind::MenuAction, ctrl->live_gen, 0, 0, 0, 0, aid, 1.0f}); }; }
  NSMenu* m = [[NSMenu alloc] initWithTitle:@"Kova"]; for (const auto& it : items) { if (!it.key_equivalent.empty() && is_system_shortcut(uint8_t(it.key_equivalent[0]), it.modifiers)) continue; NSMenuItem* mi = [[NSMenuItem alloc] initWithTitle:copy_string(it.label) action:@selector(invokeMenuAction:) keyEquivalent:copy_string(it.key_equivalent)]; mi.target = state_->menu_tgt; mi.tag = NSInteger(it.action_id); mi.enabled = it.enabled; NSEventModifierFlags fl = 0; if (it.modifiers & 1u) fl |= NSEventModifierFlagShift; if (it.modifiers & 2u) fl |= NSEventModifierFlagControl; if (it.modifiers & 4u) fl |= NSEventModifierFlagOption; if (it.modifiers & 8u) fl |= NSEventModifierFlagCommand; mi.keyEquivalentModifierMask = fl; [m addItem:mi]; }
  if (state_->app_menu) { for (NSMenuItem* old_mi in state_->app_menu.itemArray) { old_mi.target = nil; old_mi.action = nil; } [state_->app_menu removeAllItems]; } state_->app_menu = m; }
std::optional<uint32_t> MacOsNativeHost::trigger_menu_shortcut(uint32_t k, uint8_t mods) { require_main_thread(); if (!window_open() || is_system_shortcut(k, mods)) return std::nullopt;
  for (const auto& it : state_->menu_items) { if (!it.key_equivalent.empty() && uint32_t(uint8_t(it.key_equivalent[0])) == k && it.modifiers == (mods & ~16u)) { if (!it.enabled) return std::nullopt; if (wake_ctrl_) { std::lock_guard lk(wake_ctrl_->mu); if (!wake_ctrl_->alive || !wake_ctrl_->win_open) return std::nullopt; wake_ctrl_->push_ev_locked({MacOsEventKind::MenuAction, wake_ctrl_->live_gen, 0, 0, 0, 0, it.action_id, 1.0f}); } return it.action_id; } } return std::nullopt; }
std::optional<MacOsDesktopEvent> MacOsNativeHost::next_desktop_event() { require_main_thread(); if (!wake_ctrl_) return std::nullopt; std::lock_guard lk(wake_ctrl_->mu); if (!wake_ctrl_->alive || !wake_ctrl_->win_open || wake_ctrl_->ev_q.empty()) return std::nullopt; auto e = wake_ctrl_->ev_q.front(); wake_ctrl_->ev_q.pop_front(); return e; }
uint64_t MacOsNativeHost::stale_wake_drops() const noexcept { auto c = WakeControl::lookup(this); if (!c) return 0; std::lock_guard lk(c->mu); return c->stale_wakes; }
bool MacOsNativeHost::stress_async_wake_lifetime(uint32_t iterations) noexcept { if (![NSThread isMainThread]) return false; try { uint64_t prev_gen = 0; const MacOsMenuItem items[1] = {{1001, "Stress", "t", 8, true}};
  for (uint32_t it = 0; it < std::max(1u, iterations); ++it) { @autoreleasepool { std::optional<MacOsNativeHost> host; host.emplace(MacOsHostOptions{}); host->create_window(); const uint64_t g1 = host->window_generation(); if (g1 == 0 || g1 <= prev_gen) return false; prev_gen = g1;
    host->set_menu_items(items); auto waker = host->waker(); MacOsNativeHost* raw = &*host; KovaMenuTarget* saved_mt = host->state_->menu_tgt; NSMenuItem* saved_mi = host->state_->app_menu.itemArray.firstObject; KovaWindowDelegate* saved_wd = host->state_->win_del; std::atomic<bool> stop{false};
    std::thread bg([raw, waker, g1, &stop]() noexcept { while (!stop.load(std::memory_order_acquire)) { (void)raw->wake_async(g1); (void)raw->wake_async(0); (void)raw->wake_async(g1 + 999); (void)waker.wake_async(g1); (void)waker.wake_async(0); (void)raw->window_open(); (void)raw->window_generation(); (void)raw->stale_wake_drops(); } });
    struct JoinGuard { std::atomic<bool>& s; std::thread& t; ~JoinGuard() { s.store(true, std::memory_order_release); if (t.joinable()) t.join(); } } jg{stop, bg};
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, false); host->close_window(); host->create_window(); const uint64_t g2 = host->window_generation(); if (g2 <= g1) return false; prev_gen = g2;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, false); host.reset(); stop.store(true, std::memory_order_release); bg.join(); CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, false);
    if (saved_mt && saved_mi) [saved_mt invokeMenuAction:saved_mi]; if (saved_wd) { [saved_wd windowDidResignKey:nil]; [saved_wd windowShouldClose:nil]; }
    if (waker.wake_async(g1) || waker.wake_async(0) || waker.window_open() || waker.window_generation() != 0) return false; } } return true; } catch (...) { return false; } } }
extern "C" bool kova_macos_host_stress_wake_lifetime(uint32_t iterations) noexcept { return kova::ui_host::MacOsNativeHost::stress_async_wake_lifetime(iterations); }
extern "C" int32_t kova_macos_host_submit_rtp2_tape(void* cg_context, const uint8_t* tape_bytes, size_t tape_len, kova::ui_host::rtp2::Rtp2FrameSummary* out_summary) noexcept {
  using namespace kova::ui_host::rtp2;
  if (!cg_context) { const Rtp2FrameSummary summary = validate_rtp2(tape_bytes, tape_len); if (out_summary) *out_summary = summary; return static_cast<int32_t>(summary.status); }
  CGContextRef ctx = static_cast<CGContextRef>(cg_context); float opacity_stack[128]; size_t opacity_sp = 0; float current_opacity = 1.0f;
  auto add_rounded_rect = [](CGContextRef c, CGRect rect, float radius) noexcept { const CGFloat cr = std::min<CGFloat>(static_cast<CGFloat>(radius), std::min(rect.size.width, rect.size.height) * 0.5); if (cr > 0.0) { if (CGPathRef path = CGPathCreateWithRoundedRect(rect, cr, cr, nullptr)) { CGContextAddPath(c, path); CGPathRelease(path); return true; } } return false; };
  const Rtp2FrameSummary summary = decode_rtp2(tape_bytes, tape_len, [&](const Rtp2Command& cmd) noexcept {
    switch (cmd.opcode) {
      case Rtp2Opcode::PushClip: { CGContextSaveGState(ctx); const CGRect r = CGRectMake(cmd.clip.x, cmd.clip.y, cmd.clip.width, cmd.clip.height); if (cmd.clip.corner_radius > 0.0f && add_rounded_rect(ctx, r, cmd.clip.corner_radius)) CGContextClip(ctx); else CGContextClipToRect(ctx, r); break; }
      case Rtp2Opcode::PopClip: CGContextRestoreGState(ctx); break;
      case Rtp2Opcode::FillRect: { const auto col = unpack_rgba8(cmd.fill.color_rgba); CGContextSetRGBFillColor(ctx, col.r / 255.0, col.g / 255.0, col.b / 255.0, col.a / 255.0); const CGRect r = CGRectMake(cmd.fill.x, cmd.fill.y, cmd.fill.width, cmd.fill.height); if (cmd.fill.corner_radius > 0.0f && add_rounded_rect(ctx, r, cmd.fill.corner_radius)) CGContextFillPath(ctx); else CGContextFillRect(ctx, r); break; }
      case Rtp2Opcode::StrokeRect: { const auto col = unpack_rgba8(cmd.stroke.color_rgba); CGContextSetRGBStrokeColor(ctx, col.r / 255.0, col.g / 255.0, col.b / 255.0, col.a / 255.0); CGContextSetLineWidth(ctx, cmd.stroke.stroke_width); const CGRect r = CGRectMake(cmd.stroke.x, cmd.stroke.y, cmd.stroke.width, cmd.stroke.height); if (cmd.stroke.corner_radius > 0.0f && add_rounded_rect(ctx, r, cmd.stroke.corner_radius)) CGContextStrokePath(ctx); else CGContextStrokeRect(ctx, r); break; }
      case Rtp2Opcode::DrawTextRun: {
        if (cmd.text.text.empty() || cmd.text.font_size <= 0.0f) break; CGContextSaveGState(ctx);
        if (CFStringRef str = CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(cmd.text.text.data()), static_cast<CFIndex>(cmd.text.text.size()), kCFStringEncodingUTF8, false)) {
          CTFontRef font = kova::ui_host::apple_common::create_font(0, static_cast<CGFloat>(cmd.text.font_size)); const auto col = unpack_rgba8(cmd.text.color_rgba); CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
          const CGFloat comps[4] = {col.r / 255.0, col.g / 255.0, col.b / 255.0, col.a / 255.0}; CGColorRef cg_color = cs ? CGColorCreate(cs, comps) : nullptr; const void* keys[2] = {kCTFontAttributeName, kCTForegroundColorAttributeName}; const void* vals[2] = {font, cg_color};
          CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, cg_color ? 2 : 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
          CFAttributedStringRef attr_str = attrs ? CFAttributedStringCreate(kCFAllocatorDefault, str, attrs) : nullptr; CTLineRef line = attr_str ? CTLineCreateWithAttributedString(attr_str) : nullptr;
          if (line) { CGContextSetTextMatrix(ctx, CGAffineTransformIdentity); CGContextSetTextPosition(ctx, cmd.text.x, cmd.text.y); CTLineDraw(line, ctx); CFRelease(line); }
          if (attr_str) CFRelease(attr_str); if (attrs) CFRelease(attrs); if (cg_color) CFRelease(cg_color); if (cs) CFRelease(cs); if (font) CFRelease(font); CFRelease(str); }
        CGContextRestoreGState(ctx); break; }
      case Rtp2Opcode::PushOpacity: CGContextSaveGState(ctx); if (opacity_sp < 128) opacity_stack[opacity_sp] = current_opacity; ++opacity_sp; current_opacity *= cmd.opacity.opacity; CGContextSetAlpha(ctx, current_opacity); break;
      case Rtp2Opcode::PopOpacity: if (opacity_sp > 0) { --opacity_sp; if (opacity_sp < 128) current_opacity = opacity_stack[opacity_sp]; } CGContextRestoreGState(ctx); break;
      case Rtp2Opcode::PushTransform: CGContextSaveGState(ctx); CGContextTranslateCTM(ctx, cmd.transform.translate_x, cmd.transform.translate_y); CGContextScaleCTM(ctx, cmd.transform.scale_x, cmd.transform.scale_y); break;
      case Rtp2Opcode::PopTransform: CGContextRestoreGState(ctx); break;
    } });
  if (out_summary) *out_summary = summary; return static_cast<int32_t>(summary.status); }
