#include "kova/ui_host/ios_host.hpp"
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
@interface KovaIosTextView : UIView {
@public
std::vector<kova::ui::TextSpanRun> kovaTextSpans; }
@property(nonatomic, copy) NSString* kovaText;
@property(nonatomic) uint32_t kovaFontToken;
@property(nonatomic) CGFloat kovaFontSize;
@property(nonatomic, strong) UIColor* kovaColor;
@end
@implementation KovaIosTextView
- (void)drawRect:(CGRect)r { (void)r; if (self.kovaText.length == 0) { return; } auto ctx = UIGraphicsGetCurrentContext(); auto f = kova::ui_host::apple_common::create_styled_text_frame(
self.kovaText, self.kovaFontToken, self.kovaFontSize, [self.kovaColor resolvedColorWithTraitCollection:self.traitCollection].CGColor, kovaTextSpans, self.bounds.size);
CGContextSaveGState(ctx); CGContextSetTextMatrix(ctx, CGAffineTransformIdentity); CGContextTranslateCTM(ctx, 0, self.bounds.size.height); CGContextScaleCTM(ctx, 1, -1);
kova::ui_host::apple_common::draw_styled_text_frame(ctx, f, self.kovaText, kovaTextSpans); CGContextRestoreGState(ctx); CFRelease(f); } - (void)traitCollectionDidChange:(UITraitCollection*)prev {
[super traitCollectionDidChange:prev]; if ([self.traitCollection hasDifferentColorAppearanceComparedToTraitCollection:prev]) { [self setNeedsDisplay]; } }
@end
@interface KovaIosCanvasLayer : CALayer
@property(nonatomic) BOOL kovaHasSurface;
@end
@implementation KovaIosCanvasLayer
- (void)display { if (!self.kovaHasSurface) { [super display]; } }
@end
@interface KovaIosCanvasView : UIView
@end
@implementation KovaIosCanvasView
+ (Class)layerClass { return KovaIosCanvasLayer.class; }
@end
namespace kova::ui_host { namespace { using apple_common::copy_string; using apple_common::utf8; using ui::NodeId; using ui::PrimitiveKind; using ui::Role; using ui::kNoNode; void require_main_thread() {
if (![NSThread isMainThread]) { throw std::logic_error("UIKit host requires the main thread"); } } struct LayerTx {
LayerTx() { [CATransaction begin]; [CATransaction setDisableActions:YES]; } ~LayerTx() { [CATransaction commit]; } }; UIColor* rgba(uint32_t col) {
constexpr CGFloat b = 1.0 / 255.0; const auto c = host_rgba8(col); return [UIColor colorWithRed:c.r * b green:c.g * b blue:c.b * b alpha:c.a * b]; }
void configure_accessibility(UIView* v, Role role, NSString* lbl) { v.accessibilityLabel = lbl.length ? lbl : nil; if (role == Role::None) { return; }
if (role == Role::Dialog || role == Role::Group) { v.accessibilityContainerType = UIAccessibilityContainerTypeSemanticGroup; return; }
if (role == Role::List) { v.accessibilityContainerType = UIAccessibilityContainerTypeList; return; } if (role == Role::ListItem) {
v.accessibilityContainerType = UIAccessibilityContainerTypeSemanticGroup; v.isAccessibilityElement = lbl.length != 0; return; } v.isAccessibilityElement = YES;
if (role == Role::Heading) { v.accessibilityTraits |= UIAccessibilityTraitHeader; } else if (role == Role::Paragraph || role == Role::Text) { v.accessibilityTraits |= UIAccessibilityTraitStaticText; }
else if (role == Role::Button || role == Role::Option) { v.accessibilityTraits |= UIAccessibilityTraitButton; } else if (role == Role::Link) { v.accessibilityTraits |= UIAccessibilityTraitLink; }
else if (role == Role::Image) { v.accessibilityTraits |= UIAccessibilityTraitImage; }
else if (role == Role::Status) { v.accessibilityTraits |= UIAccessibilityTraitStaticText | UIAccessibilityTraitUpdatesFrequently; } }
id<UITextInput> editing_input(UIView* v) { if (v.isFirstResponder && [v conformsToProtocol:@protocol(UITextInput)]) { return (id<UITextInput>)v; }
for (UIView* c in v.subviews) { if (auto in = editing_input(c)) { return in; } } return nil; } struct NodeSlot { UIView* view = nil; UIScrollView* scroll = nil; UITextField* field = nil; UITextView* editor = nil;
KovaIosTextView* label = nil; UIImageView* image = nil; PrimitiveKind kind = PrimitiveKind::View; Role role = Role::None; NSString* text = @"";
id<UITextInput> input() const { return field ? (id<UITextInput>)field : editor; } void apply_transform(const KovaMountComposite& c) const {
view.layer.affineTransform = CGAffineTransformMake(c.a, c.b, c.c, c.d, c.tx, c.ty); view.layer.opacity = std::clamp(c.opacity, 0.0f, 1.0f); } }; }
struct IosNativeHost::State { IosHostOptions options; KovaScene* scene = nullptr; UIViewController* screen = nil;
UINavigationController* navigation = nil; UITabBar* tab_bar = nil; NSLayoutConstraint* content_bottom = nil;
__weak UIViewController* attached_parent = nil; __weak UIViewController* sheet = nil; bool sheet_presenting = false; std::optional<bool> sheet_dismissal;
UIAlertController* confirmation = nil; __weak UIViewController* confirmation_presenter = nil;
bool confirmation_presenting = false, confirmation_dismiss_requested = false; std::function<void(bool)> confirmation_resolution; std::string confirmation_text;
NodeSlot root; std::unordered_map<NodeId, NodeSlot> views; std::vector<id> editing_observers; bool human_editing = false;
State() : scene(kova_scene_create(KOVA_SCENE_FLAG_NONE)) {} ~State() { if (scene) { kova_scene_destroy(scene); } } NodeSlot& get(NodeId id) {
if (id == kNoNode) { return root; } auto it = views.find(id); if (it == views.end()) { throw std::out_of_range("unknown iOS host node"); } return it->second;
} UIViewController* presenter() const { return navigation.topViewController; } void sync_editing_flags() { kova_scene_set_global_editing(scene, human_editing);
for (const auto& [id, s] : views) { if (auto in = s.input()) { (void)kova_scene_set_node_editing(scene, id, s.view.isFirstResponder, in.markedTextRange != nil); }
} } void sync_node_text(NodeId id, NodeSlot& s, const KovaSceneNodeSnapshotC& sn) { uint32_t len = 0; const char* raw = kova_scene_node_text(scene, id, &len);
NSString* val = copy_string(raw ? std::string_view{raw, len} : std::string_view{});
const uint32_t tok = sn.font_token | (sn.tabular_nums ? apple_common::tabular_nums : 0); const float fsz = sn.font_size > 0 ? sn.font_size : 14.0f;
if (s.input()) { UIFont* f = CFBridgingRelease(apple_common::create_font(tok, fsz));
if (s.field) { if (![s.field.font isEqual:f]) { s.field.font = f; } if (![s.field.text isEqualToString:val]) { s.field.text = val; } } else {
if (![s.editor.font isEqual:f]) { s.editor.font = f; } if (![s.editor.text isEqualToString:val]) { s.editor.text = val; } } } else if (s.label) {
s.label.kovaText = val; s.label.kovaFontToken = tok; s.label.kovaFontSize = fsz; uint32_t nl = 0; (void)kova_scene_node_name(scene, id, &nl);
if (nl == 0) { s.label.accessibilityLabel = val; } [s.label setNeedsDisplay]; } s.text = val; } void flush_deferred_text() { sync_editing_flags();
if (kova_scene_deferred_text_count(scene) == 0 || kova_scene_flush_deferred_text(scene) == 0) { return; } for (auto& [id, s] : views) { if (s.input() && !kova_scene_is_node_editing(scene, id)) {
KovaSceneNodeSnapshotC sn{}; if (kova_scene_get_node(scene, id, &sn)) { sync_node_text(id, s, sn); } } } } void sync_virtual_ax(NodeId id, NodeSlot& s) const {
const uint32_t vc = kova_scene_virtual_ax_children(scene, id, nullptr, 0); if (!vc) { s.view.accessibilityElements = nil; return; }
std::vector<uint32_t> vids(vc); (void)kova_scene_virtual_ax_children(scene, id, vids.data(), vc); NSMutableArray* els = [NSMutableArray arrayWithCapacity:vc];
for (uint32_t vid : vids) { KovaVirtualAxItemC vi{}; if (!kova_scene_get_virtual_ax_item(scene, id, vid, &vi)) continue;
UIAccessibilityElement* el = [[UIAccessibilityElement alloc] initWithAccessibilityContainer:s.view];
el.accessibilityIdentifier = copy_string({vi.stable_key_utf8, vi.stable_key_len}); el.accessibilityLabel = copy_string({vi.label_utf8, vi.label_len});
if (vi.value_len) el.accessibilityValue = copy_string({vi.value_utf8, vi.value_len});
UIAccessibilityTraits tr = UIAccessibilityTraitNone; const auto rl = static_cast<Role>(vi.role);
if (rl == Role::Heading || vi.heading_level) tr |= UIAccessibilityTraitHeader; if (rl == Role::Button || (vi.flags & 1)) tr |= UIAccessibilityTraitButton;
if (rl == Role::Link) tr |= UIAccessibilityTraitLink; if (rl == Role::Image) tr |= UIAccessibilityTraitImage;
if (vi.flags & 4) tr |= UIAccessibilityTraitSelected; if (vi.flags & 8) tr |= UIAccessibilityTraitNotEnabled; el.accessibilityTraits = tr;
el.accessibilityFrameInContainerSpace = CGRectMake(vi.local_bounds.x, vi.local_bounds.y, vi.local_bounds.w, vi.local_bounds.h); [els addObject:el]; }
s.view.isAccessibilityElement = NO; s.view.accessibilityElements = els; } void sync_parent(NodeId pid) {
if (pid != kNoNode && !views.contains(pid)) { return; } auto& p = get(pid); const uint32_t n = kova_scene_paint_children(scene, pid, nullptr, 0);
std::vector<uint32_t> ord(n); if (n > 0) { (void)kova_scene_paint_children(scene, pid, ord.data(), n); }
for (uint32_t cid : ord) { if (auto it = views.find(cid); it != views.end()) { [p.view addSubview:it->second.view]; } } if (p.scroll) {
CGSize sz = p.view.bounds.size; for (uint32_t cid : ord) { KovaSceneNodeSnapshotC cs{}; if (kova_scene_get_node(scene, cid, &cs)) {
sz.width = std::max(sz.width, double{cs.bounds.x} + cs.bounds.w); sz.height = std::max(sz.height, double{cs.bounds.y} + cs.bounds.h); } }
if (!CGSizeEqualToSize(p.scroll.contentSize, sz)) { p.scroll.contentSize = sz; } } } void dismiss_sheet(bool animated) { auto c = sheet; UIAlertController* alert = nil; std::function<void(bool)> denied;
if (confirmation && c && (confirmation_presenter == c || confirmation.presentingViewController == c || c.presentedViewController == confirmation)) {
denied = std::exchange(confirmation_resolution, {}); confirmation_text.clear(); if (confirmation_presenting) { confirmation_dismiss_requested = true; }
else { alert = confirmation; confirmation = nil; confirmation_presenter = nil; confirmation_dismiss_requested = false; } } if (sheet_presenting) {
if (alert) { if (auto* p = alert.presentingViewController ?: c) { [p dismissViewControllerAnimated:NO completion:nil]; } } if (denied) { denied(false); }
sheet_dismissal = animated; return; } sheet = nil; sheet_dismissal.reset(); if (alert) { if (auto* p = alert.presentingViewController ?: c) { [p dismissViewControllerAnimated:NO completion:nil]; } }
if (c.presentingViewController) { [c dismissViewControllerAnimated:animated completion:nil]; } if (denied) { denied(false); } } void dismiss_alert() {
auto a = confirmation; confirmation = nil; confirmation_presenter = nil; confirmation_dismiss_requested = false;
[a.presentingViewController dismissViewControllerAnimated:NO completion:nil]; } void finish_confirmation(bool ok, bool dismiss) {
if (!confirmation || confirmation_dismiss_requested) { return; } confirmation_text.clear(); auto cb = std::exchange(confirmation_resolution, {});
if (!dismiss) { confirmation = nil; confirmation_presenter = nil; } else if (confirmation_presenting) { confirmation_dismiss_requested = true; }
else { dismiss_alert(); } if (cb) { cb(ok); } } void detach() { if (!attached_parent || navigation.parentViewController != attached_parent) { return; }
[navigation willMoveToParentViewController:nil]; [navigation.view removeFromSuperview]; [navigation removeFromParentViewController]; attached_parent = nil; } };
IosNativeHost::IosNativeHost(IosHostOptions options) { require_main_thread(); state_ = std::make_shared<State>(); auto& s = *state_; s.options = std::move(options);
s.screen = [UIViewController new]; s.screen.title = copy_string(s.options.title); s.screen.view.backgroundColor = UIColor.systemBackgroundColor;
s.root.view = [UIView new]; s.root.view.translatesAutoresizingMaskIntoConstraints = NO; [s.screen.view addSubview:s.root.view];
auto safe = s.screen.view.safeAreaLayoutGuide; s.content_bottom = [s.root.view.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor]; [NSLayoutConstraint activateConstraints:@[
[s.root.view.topAnchor constraintEqualToAnchor:safe.topAnchor], [s.root.view.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor],
[s.root.view.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor], s.content_bottom]];
s.navigation = [[UINavigationController alloc] initWithRootViewController:s.screen]; s.navigation.navigationBarHidden = !s.options.shows_navigation_bar;
const std::weak_ptr<State> weak = state_; for (NSNotificationName nm in @[UITextFieldTextDidEndEditingNotification, UITextViewTextDidEndEditingNotification]) {
s.editing_observers.push_back([NSNotificationCenter.defaultCenter addObserverForName:nm object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*) {
dispatch_async(dispatch_get_main_queue(), ^{ if (auto st = weak.lock()) { st->flush_deferred_text(); } }); }]); } } IosNativeHost::~IosNativeHost() {
assert([NSThread isMainThread]); for (id obs : state_->editing_observers) { [NSNotificationCenter.defaultCenter removeObserver:obs]; }
auto pend = std::exchange(state_->confirmation_resolution, {}); state_->finish_confirmation(false, true); if (pend) { pend(false); }
dismiss_sheet(false); state_->detach(); [state_->root.view removeFromSuperview]; } void IosNativeHost::attach_to_controller(UIViewController* parent) {
require_main_thread(); if (state_->attached_parent == parent) { return; } state_->detach(); if (!parent) { return; }
auto nav = state_->navigation; [parent addChildViewController:nav]; nav.view.frame = parent.view.bounds; nav.view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
[parent.view addSubview:nav.view]; [nav didMoveToParentViewController:parent]; state_->attached_parent = parent; } void IosNativeHost::apply(ui::MountBatch batch) {
require_main_thread(); const LayerTx tx; state_->flush_deferred_text(); state_->sync_editing_flags(); std::unordered_map<NodeId, KovaMountComposite> prev;
for (uint32_t i = 0; i < batch.size(); ++i) { const auto op = batch.op(i); if (op.opcode == KOVA_MOUNT_CREATE_NODE) { (void)ui::mount_accessibility(batch, op.payload.create); }
else if (op.opcode == KOVA_MOUNT_SET_TEXT && (!std::isfinite(op.payload.text.font_size) || op.payload.text.font_size <= 0)) {
throw std::invalid_argument("invalid UI font size"); } else if (op.opcode == KOVA_MOUNT_SET_COMPOSITE) {
KovaSceneNodeSnapshotC sn{}; if (kova_scene_get_node(state_->scene, op.node_id, &sn)) { prev[op.node_id] = sn.target_composite; } } } KovaSceneApplyStatsC stats{};
if (kova_scene_apply_mount_batch(state_->scene, reinterpret_cast<const uint8_t*>(batch.bytes().data()), batch.bytes().size(), &stats) != KOVA_SCENE_OK) {
throw std::invalid_argument("invalid MountBatch"); } const uint32_t rn = kova_scene_retired_nodes(state_->scene, nullptr, 0); if (rn > 0) {
std::vector<uint32_t> ret(rn); (void)kova_scene_retired_nodes(state_->scene, ret.data(), rn); for (uint32_t rid : ret) {
if (auto it = state_->views.find(rid); it != state_->views.end()) { [it->second.view removeFromSuperview]; state_->views.erase(it); } } }
std::unordered_set<NodeId> tparents, tnodes, sc_off; for (uint32_t i = 0; i < batch.size(); ++i) { const auto op = batch.op(i); if (!kova_scene_contains(state_->scene, op.node_id)) { continue; }
tnodes.insert(op.node_id); KovaSceneNodeSnapshotC sn{}; if (!kova_scene_get_node(state_->scene, op.node_id, &sn)) { continue; }
if (op.opcode == KOVA_MOUNT_CREATE_NODE || op.opcode == KOVA_MOUNT_MOVE_NODE || op.opcode == KOVA_MOUNT_SET_BOUNDS) { tparents.insert(sn.parent);
if (sn.primitive == uint8_t(PrimitiveKind::Scroll) || sn.primitive == uint8_t(PrimitiveKind::VirtualList)) { tparents.insert(op.node_id); } }
if (op.opcode == KOVA_MOUNT_SET_COMPOSITE) { const auto pit = prev.find(op.node_id); const float px = pit != prev.end() ? pit->second.scroll_x : 0, py = pit != prev.end() ? pit->second.scroll_y : 0;
if (sn.target_composite.scroll_x != px || sn.target_composite.scroll_y != py) { sc_off.insert(op.node_id); } } if (!state_->views.contains(op.node_id)) {
NodeSlot s; s.kind = static_cast<PrimitiveKind>(sn.primitive); s.role = static_cast<Role>(sn.role); switch (s.kind) { case PrimitiveKind::View: case PrimitiveKind::Overlay: s.view = [UIView new]; break;
case PrimitiveKind::Canvas: s.view = [KovaIosCanvasView new]; break; case PrimitiveKind::Text: s.view = s.label = [KovaIosTextView new]; s.label.kovaColor = UIColor.labelColor;
s.label.opaque = NO; s.label.userInteractionEnabled = NO; s.label.contentMode = UIViewContentModeRedraw; break; case PrimitiveKind::Image: s.view = s.image = [UIImageView new]; break;
case PrimitiveKind::Scroll: case PrimitiveKind::VirtualList: s.view = s.scroll = [UIScrollView new]; s.scroll.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever; break;
case PrimitiveKind::Input: if (state_->options.input_kind && state_->options.input_kind(op.node_id) == IosInputKind::Multiline) { s.view = s.editor = [UITextView new]; }
else { s.view = s.field = [UITextField new]; } break; } s.view.layer.anchorPoint = CGPointZero; s.view.layer.cornerCurve = kCACornerCurveContinuous;
uint32_t nl = 0; const char* nm = kova_scene_node_name(state_->scene, op.node_id, &nl);
configure_accessibility(s.view, s.role, copy_string(nm ? std::string_view{nm, nl} : std::string_view{})); state_->views.emplace(op.node_id, std::move(s)); } }
if (rn > 0) { tparents.insert(kNoNode); for (const auto& [id, s] : state_->views) { if (s.scroll) { tparents.insert(id); } } } for (NodeId id : tnodes) {
auto& s = state_->views.at(id); KovaSceneNodeSnapshotC sn{}; if (!kova_scene_get_node(state_->scene, id, &sn)) { continue; }
s.view.layer.position = CGPointMake(sn.bounds.x, sn.bounds.y); CGRect vp = s.view.bounds; vp.size = CGSizeMake(sn.bounds.w, sn.bounds.h); s.view.bounds = vp;
s.view.layer.borderWidth = sn.border_width; s.view.layer.needsDisplayOnBoundsChange = sn.repaint_layer != 0; CALayer* l = s.view.layer; l.backgroundColor = rgba(sn.paint.bg).CGColor;
l.borderColor = rgba(sn.paint.border_color).CGColor; l.cornerRadius = std::max(0.0f, sn.paint.radius);
static constexpr float sop[] = {0, 0.16f, 0.22f, 0.28f}; static constexpr CGFloat sr[] = {0, 2, 5, 10}, so[] = {0, 1, 3, 6};
const auto sh = sn.paint.shadow < 4 ? sn.paint.shadow : 0; l.shadowOpacity = sop[sh]; l.shadowRadius = sr[sh]; l.shadowOffset = CGSizeMake(0, so[sh]);
if (s.label || s.field || s.editor) { UIColor* col = sn.paint.color ? rgba(sn.paint.color) : UIColor.labelColor;
if (s.label && ![s.label.kovaColor isEqual:col]) { s.label.kovaColor = col; [s.label setNeedsDisplay]; }
if (s.field && ![s.field.textColor isEqual:col]) { s.field.textColor = col; } if (s.editor && ![s.editor.textColor isEqual:col]) { s.editor.textColor = col; }
} if (!(s.input() && kova_scene_is_node_editing(state_->scene, id))) { state_->sync_node_text(id, s, sn); } if (s.label) {
uint32_t sc = 0; const auto* sp = kova_scene_node_text_spans(state_->scene, id, &sc); s.label->kovaTextSpans.assign(sp, sp + sc); [s.label setNeedsDisplay]; }
s.apply_transform(sn.presented_composite); state_->sync_virtual_ax(id, s); } for (NodeId pid : tparents) { state_->sync_parent(pid); } for (NodeId sid : sc_off) {
if (auto it = state_->views.find(sid); it != state_->views.end() && it->second.scroll) { KovaSceneNodeSnapshotC sn{};
if (kova_scene_get_node(state_->scene, sid, &sn)) { it->second.scroll.contentOffset = CGPointMake(sn.target_composite.scroll_x, sn.target_composite.scroll_y);
} } } } UIView* IosNativeHost::native_view() const { require_main_thread(); return state_->root.view; } UIView* IosNativeHost::native_view_of(NodeId id) const { require_main_thread(); return state_->get(id).view; }
CALayer* IosNativeHost::native_layer_of(NodeId id) const { return hatch<UIView>(id).layer; } UINavigationController* IosNativeHost::navigation_controller() const { require_main_thread(); return state_->navigation; }
UINavigationBar* IosNativeHost::navigation_bar() const { return navigation_controller().navigationBar; } UITabBar* IosNativeHost::tab_bar() {
require_main_thread(); auto& s = *state_; if (s.tab_bar) { return s.tab_bar; } s.tab_bar = [UITabBar new]; s.tab_bar.translatesAutoresizingMaskIntoConstraints = NO;
[s.screen.view addSubview:s.tab_bar]; s.content_bottom.active = NO; [NSLayoutConstraint activateConstraints:@[ [s.root.view.bottomAnchor constraintEqualToAnchor:s.tab_bar.topAnchor],
[s.tab_bar.leadingAnchor constraintEqualToAnchor:s.screen.view.leadingAnchor], [s.tab_bar.trailingAnchor constraintEqualToAnchor:s.screen.view.trailingAnchor],
[s.tab_bar.bottomAnchor constraintEqualToAnchor:s.screen.view.safeAreaLayoutGuide.bottomAnchor]]]; return s.tab_bar; }
bool IosNativeHost::present_sheet(UIViewController* c, IosSheetOptions opts, bool anim) { require_main_thread(); auto p = state_->presenter();
if (!c || c == p || c.parentViewController || c.presentingViewController || !p.viewIfLoaded.window ||
p.presentedViewController || p.isBeingDismissed) { return false; } c.modalPresentationStyle = UIModalPresentationPageSheet;
UISheetPresentationController* sh = c.sheetPresentationController; if (!sh) { return false; }
sh.detents = opts.medium_detent ? @[UISheetPresentationControllerDetent.mediumDetent, UISheetPresentationControllerDetent.largeDetent] : @[UISheetPresentationControllerDetent.largeDetent];
sh.prefersGrabberVisible = opts.shows_grabber; state_->sheet = c; state_->sheet_presenting = true; const std::weak_ptr<State> weak = state_; [p presentViewController:c animated:anim completion:^{
if (auto st = weak.lock()) { st->sheet_presenting = false; if (st->sheet_dismissal) { st->dismiss_sheet(*st->sheet_dismissal); } }
else if (c.presentingViewController) { [c dismissViewControllerAnimated:NO completion:nil]; } }]; return true; } void IosNativeHost::dismiss_sheet(bool anim) { require_main_thread(); state_->dismiss_sheet(anim); }
UISheetPresentationController* IosNativeHost::native_sheet() const { require_main_thread(); auto sh = state_->sheet;
return !state_->sheet_dismissal && sh.presentingViewController ? sh.sheetPresentationController : nil; } void IosNativeHost::haptic(IosHaptic fb) const {
require_main_thread(); if (fb == IosHaptic::Light || fb == IosHaptic::Medium || fb == IosHaptic::Heavy) {
auto st = fb == IosHaptic::Medium ? UIImpactFeedbackStyleMedium : (fb == IosHaptic::Heavy ? UIImpactFeedbackStyleHeavy : UIImpactFeedbackStyleLight);
[[[UIImpactFeedbackGenerator alloc] initWithStyle:st] impactOccurred]; } else if (fb == IosHaptic::Selection) { [[UISelectionFeedbackGenerator new] selectionChanged]; } else {
auto tp = fb == IosHaptic::Warning ? UINotificationFeedbackTypeWarning : (fb == IosHaptic::Error ? UINotificationFeedbackTypeError : UINotificationFeedbackTypeSuccess);
[[UINotificationFeedbackGenerator new] notificationOccurred:tp]; } }
void IosNativeHost::set_human_editing(bool ed) { require_main_thread(); state_->human_editing = ed; kova_scene_set_global_editing(state_->scene, ed); }
bool IosNativeHost::human_editing() const { require_main_thread(); return state_->human_editing; } bool IosNativeHost::is_human_editing() const { require_main_thread();
return state_->human_editing || editing_input(state_->root.view.window ?: state_->root.view) ||
std::ranges::any_of(state_->views, [](const auto& e) { return e.second.input() && (e.second.view.isFirstResponder || e.second.input().markedTextRange != nil); });
} bool IosNativeHost::has_marked_text() const { require_main_thread(); return editing_input(state_->root.view.window ?: state_->root.view).markedTextRange != nil ||
std::ranges::any_of(state_->views, [](const auto& e) { return e.second.input().markedTextRange != nil; }); } std::optional<NodeId> IosNativeHost::focused_editing_node() const { require_main_thread();
for (const auto& [id, s] : state_->views) { if (s.input() && s.view.isFirstResponder) { return id; } } return std::nullopt;
} void IosNativeHost::end_human_editing() { set_human_editing(false); flush_deferred_text(); } void IosNativeHost::flush_deferred_text() { require_main_thread(); state_->flush_deferred_text(); }
size_t IosNativeHost::deferred_text_updates() const { require_main_thread(); return kova_scene_deferred_text_count(state_->scene); }
bool IosNativeHost::present_confirmation(std::string prompt, std::function<void(bool)> res) {
require_main_thread(); NSString* msg = copy_string(prompt); auto p = state_->presenter(); if (auto sh = state_->sheet; sh.presentingViewController) { p = sh; }
if (state_->confirmation || !p.viewIfLoaded.window || p.presentedViewController || p.isBeingDismissed || !agent_actions_available() || is_human_editing()) { if (res) { res(false); } return false; }
auto alert = [UIAlertController alertControllerWithTitle:@"Agent confirmation" message:msg preferredStyle:UIAlertControllerStyleAlert];
const std::weak_ptr<State> weak = state_; [alert addAction:[UIAlertAction actionWithTitle:@"Deny" style:UIAlertActionStyleCancel
handler:^(UIAlertAction*) { if (auto st = weak.lock()) { st->finish_confirmation(false, false); } }]]; [alert addAction:[UIAlertAction actionWithTitle:@"Allow" style:UIAlertActionStyleDefault
handler:^(UIAlertAction*) { if (auto st = weak.lock()) { st->finish_confirmation(true, false); } }]];
state_->confirmation = alert; state_->confirmation_presenter = p; state_->confirmation_text = std::move(prompt); state_->confirmation_resolution = std::move(res);
state_->confirmation_presenting = true; [p presentViewController:alert animated:NO completion:^{
if (auto st = weak.lock()) { st->confirmation_presenting = false; if (st->confirmation_dismiss_requested) { st->dismiss_alert(); } }
else { [alert.presentingViewController dismissViewControllerAnimated:NO completion:nil]; } }];
return true; } void IosNativeHost::resolve_confirmation(bool ok) { require_main_thread(); state_->finish_confirmation(ok, true); } void IosNativeHost::dismiss_confirmation() { resolve_confirmation(false); }
bool IosNativeHost::confirmation_visible() const { require_main_thread(); return !state_->confirmation_dismiss_requested && state_->confirmation.presentingViewController != nil; }
std::string IosNativeHost::confirmation_prompt() const { require_main_thread(); return state_->confirmation_text; } bool IosNativeHost::agent_actions_available() const {
require_main_thread(); UIWindowScene* sc = state_->root.view.window.windowScene;
return sc ? sc.activationState == UISceneActivationStateForegroundActive : UIApplication.sharedApplication.applicationState == UIApplicationStateActive; }
bool IosNativeHost::set_image(NodeId id, std::span<const std::byte> enc) { require_main_thread(); auto& s = state_->get(id);
if (!s.image) { throw std::invalid_argument("image data requires an Image node"); } auto img = apple_common::decode_image(enc); if (!img) { return false; }
s.image.image = [UIImage imageWithCGImage:img]; CGImageRelease(img); return true; } void IosNativeHost::set_gpu_surface(NodeId id, IOSurfaceRef surf, double scale) {
require_main_thread(); auto& s = state_->get(id); if (s.kind != PrimitiveKind::Canvas) { throw std::invalid_argument("GpuView requires a Canvas node"); }
if (!std::isfinite(scale) || scale <= 0) { throw std::invalid_argument("invalid GpuView contents scale"); }
const LayerTx tx; auto l = (KovaIosCanvasLayer*)s.view.layer; l.kovaHasSurface = surf != nullptr; l.contentsScale = scale; l.contents = (__bridge ::id)surf; }
void IosNativeHost::set_spring(NodeId id, float w) { require_main_thread(); auto& s = state_->get(id);
if (!std::isfinite(w) || w < 0) { throw std::invalid_argument("invalid UI spring frequency"); } (void)kova_scene_configure_node_spring(state_->scene, id, 0, 0, w);
if (w == 0) { const LayerTx tx; KovaSceneNodeSnapshotC sn{}; if (kova_scene_get_node(state_->scene, id, &sn)) { s.apply_transform(sn.presented_composite); } } }
bool IosNativeHost::step_animations(double dt_sec) { require_main_thread(); apple_common::CompositeSpring::validate_timestep(dt_sec);
if (dt_sec == 0 || !kova_scene_springs_active(state_->scene)) { return kova_scene_springs_active(state_->scene); }
const uint32_t rem = kova_scene_step_springs(state_->scene, static_cast<float>(dt_sec)); const LayerTx tx;
for (const auto& [id, s] : state_->views) { KovaSceneNodeSnapshotC sn{}; if (kova_scene_get_node(state_->scene, id, &sn)) { s.apply_transform(sn.presented_composite); } }
return rem > 0; } size_t IosNativeHost::node_count() const { require_main_thread(); return kova_scene_node_count(state_->scene); }
ui::Rect IosNativeHost::bounds_of(NodeId id) const { require_main_thread(); KovaSceneNodeSnapshotC sn{};
if (!kova_scene_get_node(state_->scene, id, &sn)) { throw std::out_of_range("unknown iOS host node"); } return sn.bounds;
} std::string IosNativeHost::text_of(NodeId id) const { require_main_thread(); const auto& s = state_->get(id);
return utf8(s.field ? s.field.text : (s.editor ? s.editor.text : s.text)); } ui::NodeId IosNativeHost::hit_test(ui::Viewport vp, float x, float y) const {
require_main_thread(); return kova_scene_hit_test(state_->scene, 0, 0, vp.w, vp.h, x, y, nullptr, nullptr, nullptr); }
bool IosNativeHost::set_virtual_ax_subtree(NodeId id, std::span<const KovaVirtualAxItemC> items) { require_main_thread(); const bool ok = kova_scene_set_virtual_ax_subtree(state_->scene, id, items.data(), uint32_t(items.size())); if (ok && state_->views.contains(id)) state_->sync_virtual_ax(id, state_->views.at(id)); return ok; }
std::string IosNativeHost::accessibility_tree_json() const { require_main_thread(); return scene_read_json([this](char* b, size_t c) { return kova_scene_accessibility_json(state_->scene, true, b, c); }); }
std::string IosNativeHost::agent_snapshot() const { require_main_thread(); return scene_read_json([this](char* b, size_t c) { return kova_scene_agent_snapshot_json(state_->scene, b, c); }); }
std::string IosNativeHost::agent_query(std::string_view req) const {
require_main_thread(); return scene_read_json([this, req](char* b, size_t c) { return kova_scene_agent_query_json(state_->scene, req.data(), req.size(), b, c); }); }
std::string IosNativeHost::agent_act(std::string_view req) { require_main_thread(); kova_scene_set_global_editing(state_->scene, is_human_editing());
auto res = scene_read_json([this, req](char* b, size_t c) { return kova_scene_agent_act_json(state_->scene, req.data(), req.size(), b, c); });
kova_scene_set_global_editing(state_->scene, state_->human_editing); return res; }
ui::ShapedText IosNativeHost::measure_text(std::string_view t, uint32_t tok, float sz, float w) { return apple_common::measure_text(t, tok, sz, w); } }
