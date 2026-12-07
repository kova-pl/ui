#include "kova/ui_host/ios_host.hpp"
#include "kova/ui_host/host_node_table.hpp"

#include "../apple_common/agent_bridge.hpp"
#include "kova/ui/paint_color.hpp"

#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

@interface KovaIosTextView : UIView {
@public
    std::vector<kova::ui::TextSpanRun> kovaTextSpans;
}
@property(nonatomic, copy) NSString* kovaText;
@property(nonatomic) uint32_t kovaFontToken;
@property(nonatomic) CGFloat kovaFontSize;
@property(nonatomic, strong) UIColor* kovaColor;
@end

@implementation KovaIosTextView
- (void)drawRect:(CGRect)rect {
    (void)rect;
    if (self.kovaText.length == 0) return;
    auto context = UIGraphicsGetCurrentContext();
    auto frame = kova::ui_host::apple_common::create_styled_text_frame(
        self.kovaText, self.kovaFontToken, self.kovaFontSize,
        [self.kovaColor resolvedColorWithTraitCollection:self.traitCollection].CGColor,
        kovaTextSpans, self.bounds.size);
    CGContextSaveGState(context);
    CGContextSetTextMatrix(context, CGAffineTransformIdentity);
    CGContextTranslateCTM(context, 0, self.bounds.size.height);
    CGContextScaleCTM(context, 1, -1);
    kova::ui_host::apple_common::draw_styled_text_frame(context, frame, self.kovaText, kovaTextSpans);
    CGContextRestoreGState(context);
    CFRelease(frame);
}

- (void)traitCollectionDidChange:(UITraitCollection*)previous {
    [super traitCollectionDidChange:previous];
    if ([self.traitCollection hasDifferentColorAppearanceComparedToTraitCollection:previous]) {
        [self setNeedsDisplay];
    }
}
@end

@interface KovaIosCanvasLayer : CALayer
@property(nonatomic) BOOL kovaHasSurface;
@end

@implementation KovaIosCanvasLayer
- (void)display {
    // Preserve the producer's contents across UIKit repaint invalidations.
    if (!self.kovaHasSurface) [super display];
}
@end

@interface KovaIosCanvasView : UIView
@end

@implementation KovaIosCanvasView
+ (Class)layerClass { return KovaIosCanvasLayer.class; }
@end

namespace kova::ui_host {
namespace {

using apple_common::copy_string;
using apple_common::utf8;
using ui::NodeId;
using ui::PrimitiveKind;
using ui::Role;
using ui::kNoNode;

void require_main_thread() {
    if (![NSThread isMainThread]) throw std::logic_error("UIKit host requires the main thread");
}

class LayerTransaction {
public:
    LayerTransaction() {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
    }
    ~LayerTransaction() { [CATransaction commit]; }
};

UIColor* rgba(uint32_t color) {
    constexpr CGFloat byte = 1.0 / 255;
    const auto c = ui::rgba8_from_rrggbbaa(color);
    return [UIColor colorWithRed:c.r * byte green:c.g * byte blue:c.b * byte alpha:c.a * byte];
}

void configure_accessibility(UIView* view, Role role, NSString* label) {
    view.accessibilityLabel = label.length ? label : nil;
    switch (role) {
    case Role::None: return;
    case Role::Dialog:
    case Role::Group: view.accessibilityContainerType = UIAccessibilityContainerTypeSemanticGroup; return;
    case Role::List: view.accessibilityContainerType = UIAccessibilityContainerTypeList; return;
    case Role::ListItem:
        view.accessibilityContainerType = UIAccessibilityContainerTypeSemanticGroup;
        view.isAccessibilityElement = label.length != 0;
        return;
    default: break;
    }
    view.isAccessibilityElement = YES;
    switch (role) {
    case Role::Heading: view.accessibilityTraits |= UIAccessibilityTraitHeader; break;
    case Role::Paragraph:
    case Role::Text: view.accessibilityTraits |= UIAccessibilityTraitStaticText; break;
    case Role::Button:
    case Role::Option: view.accessibilityTraits |= UIAccessibilityTraitButton; break;
    case Role::Link: view.accessibilityTraits |= UIAccessibilityTraitLink; break;
    case Role::Image: view.accessibilityTraits |= UIAccessibilityTraitImage; break;
    case Role::Status:
        view.accessibilityTraits |= UIAccessibilityTraitStaticText | UIAccessibilityTraitUpdatesFrequently;
        break;
    default: break;
    }
}

id<UITextInput> editing_input(UIView* view) {
    if (view.isFirstResponder && [view conformsToProtocol:@protocol(UITextInput)]) {
        return (id<UITextInput>)view;
    }
    for (UIView* child in view.subviews) {
        if (auto input = editing_input(child)) return input;
    }
    return nil;
}

struct TextUpdate {
    NSString* value;
    uint32_t font_token;
    float font_size;
};

struct Node {
    UIView* view = nil;
    UIScrollView* scroll = nil;
    UITextField* field = nil;
    UITextView* editor = nil;
    KovaIosTextView* label = nil;
    UIImageView* image = nil;
    NodeId parent = kNoNode;
    std::vector<NodeId> children;
    PrimitiveKind kind = PrimitiveKind::View;
    Role role = Role::None;
    ui::AccessibilityMetadata accessibility;
    std::string name;
    NSString* text = @"";
    ui::Rect bounds{};
    apple_common::CompositeSpring spring;

    id<UITextInput> input() const {
        return field ? (id<UITextInput>)field : editor;
    }

    bool should_defer(bool guard) const {
        return input() && (guard || view.isFirstResponder || input().markedTextRange != nil);
    }

    void set_bounds(const KovaMountBounds& spec) {
        if (bounds != spec.rect) {
            bounds = spec.rect;
            view.layer.position = CGPointMake(bounds.x, bounds.y);
            // Keep the UIScrollView's bounds origin (the native scroll offset).
            CGRect viewport = view.bounds;
            viewport.size = CGSizeMake(bounds.w, bounds.h);
            view.bounds = viewport;
        }
        view.layer.borderWidth = spec.border_width;
    }

    void set_repaint_boundary(bool enabled) {
        view.layer.needsDisplayOnBoundsChange = enabled;
        [view setNeedsDisplay];
    }

    void set_paint(const ui::Paint& paint) {
        CALayer* layer = view.layer;
        layer.backgroundColor = rgba(paint.bg).CGColor;
        layer.borderColor = rgba(paint.border_color).CGColor;
        layer.cornerRadius = std::max(0.0f, paint.radius);
        static constexpr float opacity[] = {0, 0.16f, 0.22f, 0.28f};
        static constexpr CGFloat radius[] = {0, 2, 5, 10};
        static constexpr CGFloat offset[] = {0, 1, 3, 6};
        const auto shadow = paint.shadow < std::size(opacity) ? paint.shadow : 0;
        layer.shadowOpacity = opacity[shadow];
        layer.shadowRadius = radius[shadow];
        layer.shadowOffset = CGSizeMake(0, offset[shadow]);
        if (label || field || editor) {
            UIColor* color = paint.color ? rgba(paint.color) : UIColor.labelColor;
            if (label && ![label.kovaColor isEqual:color]) {
                label.kovaColor = color;
                [label setNeedsDisplay];
            }
            if (field && ![field.textColor isEqual:color]) field.textColor = color;
            if (editor && ![editor.textColor isEqual:color]) editor.textColor = color;
        }
    }

    void set_text(const TextUpdate& update) {
        const auto& [value, font_token, font_size] = update;
        if (input()) {
            UIFont* font = CFBridgingRelease(apple_common::create_font(font_token, font_size));
            if (field) {
                if (![field.font isEqual:font]) field.font = font;
                if (![field.text isEqualToString:value]) field.text = value;
            } else {
                if (![editor.font isEqual:font]) editor.font = font;
                if (![editor.text isEqualToString:value]) editor.text = value;
            }
        } else if (label) {
            label.kovaText = value;
            label.kovaFontToken = font_token;
            label.kovaFontSize = font_size;
            if (name.empty()) label.accessibilityLabel = value;
            [label setNeedsDisplay];
        }
        text = value;
    }

    void set_text_spans(std::vector<ui::TextSpanRun> spans) {
        if (!label) return;
        label->kovaTextSpans = std::move(spans);
        [label setNeedsDisplay];
    }

    void apply_transform() const {
        const auto [a, b, c, d, tx, ty, opacity] = spring.sample();
        view.layer.affineTransform = CGAffineTransformMake(a, b, c, d, tx, ty);
        view.layer.opacity = opacity;
    }
};

} // namespace

struct IosNativeHost::State {
    IosHostOptions options;
    UIViewController* screen = nil;
    UINavigationController* navigation = nil;
    UITabBar* tab_bar = nil;
    NSLayoutConstraint* content_bottom = nil;
    __weak UIViewController* attached_parent = nil;
    __weak UIViewController* sheet = nil;
    bool sheet_presenting = false;
    std::optional<bool> sheet_dismissal;
    UIAlertController* confirmation = nil;
    __weak UIViewController* confirmation_presenter = nil;
    bool confirmation_presenting = false;
    bool confirmation_dismiss_requested = false;
    std::function<void(bool)> confirmation_resolution;
    std::string confirmation_text;
    Node root;
    HostPagedNodeMap<Node> nodes;
    std::unordered_map<NodeId, TextUpdate> deferred_text;
    std::unordered_set<NodeId> animating;
    std::vector<id> editing_observers;
    bool human_editing = false;

    Node& get(NodeId id) { return id == kNoNode ? root : nodes.at(id); }

    UIViewController* presenter() const {
        return navigation.topViewController;
    }

    void dismiss_sheet(bool animated) {
        auto content = sheet;
        UIAlertController* alert = nil;
        std::function<void(bool)> denied;
        if (confirmation && content &&
            (confirmation_presenter == content ||
             confirmation.presentingViewController == content ||
             content.presentedViewController == confirmation)) {
            denied = std::exchange(confirmation_resolution, {});
            confirmation_text.clear();
            if (confirmation_presenting) {
                confirmation_dismiss_requested = true;
            } else {
                alert = confirmation;
                confirmation = nil;
                confirmation_presenter = nil;
                confirmation_dismiss_requested = false;
            }
        }
        if (sheet_presenting) {
            if (alert) {
                UIViewController* presenter = alert.presentingViewController ?: content;
                if (presenter) {
                    [presenter dismissViewControllerAnimated:NO completion:nil];
                }
            }
            if (denied) denied(false);
            sheet_dismissal = animated;
            return;
        }
        sheet = nil;
        sheet_dismissal.reset();
        if (alert) {
            UIViewController* presenter = alert.presentingViewController ?: content;
            if (presenter) {
                [presenter dismissViewControllerAnimated:NO completion:nil];
            }
        }
        if (content.presentingViewController) {
            [content dismissViewControllerAnimated:animated completion:nil];
        }
        if (denied) denied(false);
    }

    void dismiss_alert() {
        auto alert = confirmation;
        confirmation = nil;
        confirmation_presenter = nil;
        confirmation_dismiss_requested = false;
        [alert.presentingViewController dismissViewControllerAnimated:NO completion:nil];
    }

    void finish_confirmation(bool approved, bool dismiss) {
        if (!confirmation || confirmation_dismiss_requested) return;
        confirmation_text.clear();
        auto callback = std::exchange(confirmation_resolution, {});
        if (!dismiss) {
            confirmation = nil;  // UIKit dismisses the alert after an action.
            confirmation_presenter = nil;
        } else if (confirmation_presenting) {
            confirmation_dismiss_requested = true;
        } else {
            dismiss_alert();
        }
        if (callback) callback(approved);
    }

    void detach() {
        if (!attached_parent || navigation.parentViewController != attached_parent) return;
        [navigation willMoveToParentViewController:nil];
        [navigation.view removeFromSuperview];
        [navigation removeFromParentViewController];
        attached_parent = nil;
    }

    void flush_deferred_text() {
        for (auto it = deferred_text.begin(); it != deferred_text.end();) {
            auto& node = nodes.at(it->first);
            if (node.should_defer(human_editing)) {
                ++it;
            } else {
                node.set_text(it->second);
                it = deferred_text.erase(it);
            }
        }
    }

    void place(NodeId id, Node& node, Node& parent, NodeId before) {
        auto& siblings = parent.children;
        if (before != kNoNode && std::ranges::find(siblings, before) == siblings.end()) {
            throw std::invalid_argument("MountBatch sibling is in a different parent");
        }
        if (before == id) return;
        std::erase(siblings, id);
        const auto next = siblings.insert(std::ranges::find(siblings, before), id);
        // Overlays are always above normal children, including after a reorder.
        const bool overlay = node.kind == PrimitiveKind::Overlay;
        const auto is_overlay = [&](NodeId sibling) {
            return nodes.at(sibling).kind == PrimitiveKind::Overlay;
        };
        auto visual_before = std::find_if(next + 1, siblings.end(),
                                          [&](NodeId sibling) { return is_overlay(sibling) == overlay; });
        if (visual_before == siblings.end() && !overlay) {
            visual_before = std::ranges::find_if(siblings, is_overlay);
        }
        if (visual_before == siblings.end()) {
            [parent.view addSubview:node.view];
        } else {
            [parent.view insertSubview:node.view belowSubview:nodes.at(*visual_before).view];
        }
    }

    void create(NodeId id, const KovaMountCreate& create, ui::MountBatch batch) {
        if (id == kNoNode || nodes.contains(id)) throw std::invalid_argument("duplicate MountBatch node");
        Node node;
        node.kind = static_cast<PrimitiveKind>(create.primitive);
        node.role = static_cast<Role>(create.role);
        node.accessibility = ui::mount_accessibility(batch, create);
        node.parent = create.placement.parent;
        auto& parent = get(node.parent);
        (void)apple_common::accessibility_role(node.role);
        node.name = batch.string(create.name);
        NSString* name = copy_string(node.name);
        switch (node.kind) {
        case PrimitiveKind::View:
        case PrimitiveKind::Overlay: node.view = [UIView new]; break;
        case PrimitiveKind::Canvas: node.view = [KovaIosCanvasView new]; break;
        case PrimitiveKind::Text:
            node.view = node.label = [KovaIosTextView new];
            node.label.kovaColor = UIColor.labelColor;
            node.label.opaque = NO;
            node.label.userInteractionEnabled = NO;
            node.label.contentMode = UIViewContentModeRedraw;
            break;
        case PrimitiveKind::Image: node.view = node.image = [UIImageView new]; break;
        case PrimitiveKind::Scroll:
        case PrimitiveKind::VirtualList:
            node.view = node.scroll = [UIScrollView new];
            node.scroll.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
            break;
        case PrimitiveKind::Input:
            if (options.input_kind && options.input_kind(id) == IosInputKind::Multiline) {
                node.view = node.editor = [UITextView new];
            } else {
                node.view = node.field = [UITextField new];
            }
            break;
        default: throw std::invalid_argument("unknown UI primitive");
        }
        node.view.layer.anchorPoint = CGPointZero;
        node.view.layer.cornerCurve = kCACornerCurveContinuous;
        configure_accessibility(node.view, node.role, name);
        node.set_repaint_boundary((create.boundary_flags & ui::BOUNDARY_REPAINT_LAYER) != 0);
        const auto inserted = nodes.emplace(id, std::move(node)).first;
        try {
            place(id, inserted->second, parent, create.placement.before);
        } catch (...) {
            nodes.erase(inserted);
            throw;
        }
    }

    void remove(NodeId id) {
        auto& node = nodes.at(id);
        std::vector<NodeId> subtree{id};
        for (size_t i = 0; i < subtree.size(); ++i) {
            const auto& children = nodes.at(subtree[i]).children;
            subtree.insert(subtree.end(), children.begin(), children.end());
        }
        std::erase(get(node.parent).children, id);
        [node.view removeFromSuperview];
        for (NodeId removed : subtree) {
            animating.erase(removed);
            deferred_text.erase(removed);
            nodes.erase(removed);
        }
    }

    void sync_scroll_size(Node& node) {
        CGSize size = node.view.bounds.size;
        for (auto id : node.children) {
            const auto [x, y, w, h] = nodes.at(id).bounds;
            size.width = std::max(size.width, double{x} + w);
            size.height = std::max(size.height, double{y} + h);
        }
        if (!CGSizeEqualToSize(node.scroll.contentSize, size)) node.scroll.contentSize = size;
    }
};

IosNativeHost::IosNativeHost(IosHostOptions options) {
    require_main_thread();
    state_ = std::make_shared<State>();
    auto& state = *state_;
    state.options = std::move(options);
    state.screen = [UIViewController new];
    state.screen.title = copy_string(state.options.title);
    state.screen.view.backgroundColor = UIColor.systemBackgroundColor;
    state.root.view = [UIView new];
    state.root.view.translatesAutoresizingMaskIntoConstraints = NO;
    [state.screen.view addSubview:state.root.view];
    auto safe = state.screen.view.safeAreaLayoutGuide;
    state.content_bottom = [state.root.view.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor];
    [NSLayoutConstraint activateConstraints:@[
        [state.root.view.topAnchor constraintEqualToAnchor:safe.topAnchor],
        [state.root.view.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor],
        [state.root.view.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor],
        state.content_bottom,
    ]];
    state.navigation = [[UINavigationController alloc] initWithRootViewController:state.screen];
    state.navigation.navigationBarHidden = !state.options.shows_navigation_bar;

    const std::weak_ptr<State> weak = state_;
    for (NSNotificationName name in @[UITextFieldTextDidEndEditingNotification,
                                     UITextViewTextDidEndEditingNotification]) {
        auto observer = [NSNotificationCenter.defaultCenter addObserverForName:name
            object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*) {
                // UIKit may still be changing the first responder in the notification.
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (auto state = weak.lock()) state->flush_deferred_text();
                });
            }];
        state.editing_observers.push_back(observer);
    }
}

IosNativeHost::~IosNativeHost() {
    assert([NSThread isMainThread]);
    for (id observer : state_->editing_observers) {
        [NSNotificationCenter.defaultCenter removeObserver:observer];
    }
    auto pending = std::exchange(state_->confirmation_resolution, {});
    state_->finish_confirmation(false, true);
    if (pending) pending(false);
    dismiss_sheet(false);
    state_->detach();
    [state_->root.view removeFromSuperview];
}

void IosNativeHost::attach_to_controller(UIViewController* parent) {
    require_main_thread();
    if (state_->attached_parent == parent) return;
    state_->detach();
    if (!parent) return;
    auto navigation = state_->navigation;
    [parent addChildViewController:navigation];
    navigation.view.frame = parent.view.bounds;
    navigation.view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [parent.view addSubview:navigation.view];
    [navigation didMoveToParentViewController:parent];
    state_->attached_parent = parent;
}

void IosNativeHost::apply(ui::MountBatch batch) {
    require_main_thread();
    const LayerTransaction transaction;
    state_->flush_deferred_text();
    std::unordered_set<NodeId> resized_scrolls;
    std::unordered_set<NodeId> scroll_offsets;
    const auto note_scroll = [&](NodeId id) {
        if (state_->get(id).scroll) resized_scrolls.insert(id);
    };
    using enum ui::MountOpcode;
    for (uint32_t i = 0; i < batch.size(); ++i) {
        const auto op = batch.op(i);
        const auto id = op.node_id;
        const auto opcode = static_cast<ui::MountOpcode>(op.opcode);
        if (opcode == CreateNode) {
            state_->create(id, op.payload.create, batch);
            note_scroll(op.payload.create.placement.parent);
            continue;
        }
        auto& node = state_->nodes.at(id);
        switch (opcode) {
        case CreateNode: break;
        case RemoveNode:
            note_scroll(node.parent);
            state_->remove(id);
            break;
        case MoveNode:
            if (node.parent != op.payload.move.parent) {
                throw std::invalid_argument("MountBatch move must stay in the same parent");
            }
            state_->place(id, node, state_->get(node.parent), op.payload.move.before);
            break;
        case SetComposite: {
            const auto& value = op.payload.composite;
            const auto previous = node.spring.target();
            if (node.scroll && (value.scroll_x != previous.scroll_x || value.scroll_y != previous.scroll_y)) {
                scroll_offsets.insert(id);
            }
            if (node.spring.set_target(value)) {
                state_->animating.insert(id);
            } else {
                state_->animating.erase(id);
                node.apply_transform();
            }
            break;
        }
        case SetPaint: node.set_paint(op.payload.paint); break;
        case SetBounds:
            node.set_bounds(op.payload.bounds);
            note_scroll(id);
            note_scroll(node.parent);
            break;
        case SetText: {
            const auto& spec = op.payload.text;
            if ((node.input() || node.label) && (!std::isfinite(spec.font_size) || spec.font_size <= 0)) {
                throw std::invalid_argument("invalid UI font size");
            }
            const TextUpdate update{copy_string(batch.string(spec.text)), spec.font_token, spec.font_size};
            if (node.should_defer(state_->human_editing)) state_->deferred_text.insert_or_assign(id, update);
            else {
                node.set_text(update);
                state_->deferred_text.erase(id);
            }
            break;
        }
        case SetRepaintLayer: node.set_repaint_boundary(op.payload.repaint_layer != 0); break;
        case SetName: (void)batch.string(op.payload.name); break;
        case SetTextSpans: node.set_text_spans(batch.text_spans(op.payload.text_spans)); break;
        default: throw std::invalid_argument("unknown MountBatch opcode");
        }
    }
    for (auto id : resized_scrolls) {
        if (auto node = state_->nodes.find(id); node != state_->nodes.end() && node->second.scroll) {
            state_->sync_scroll_size(node->second);
        }
    }
    for (auto id : scroll_offsets) {
        if (auto node = state_->nodes.find(id); node != state_->nodes.end() && node->second.scroll) {
            const auto& value = node->second.spring.target();
            node->second.scroll.contentOffset = CGPointMake(value.scroll_x, value.scroll_y);
        }
    }
}

UIView* IosNativeHost::native_view() const {
    require_main_thread();
    return state_->root.view;
}

UIView* IosNativeHost::native_view_of(NodeId id) const {
    require_main_thread();
    return state_->nodes.at(id).view;
}

CALayer* IosNativeHost::native_layer_of(NodeId id) const {
    return hatch<UIView>(id).layer;
}

UINavigationController* IosNativeHost::navigation_controller() const {
    require_main_thread();
    return state_->navigation;
}

UINavigationBar* IosNativeHost::navigation_bar() const {
    return navigation_controller().navigationBar;
}

UITabBar* IosNativeHost::tab_bar() {
    require_main_thread();
    auto& state = *state_;
    if (state.tab_bar) return state.tab_bar;
    state.tab_bar = [UITabBar new];
    state.tab_bar.translatesAutoresizingMaskIntoConstraints = NO;
    [state.screen.view addSubview:state.tab_bar];
    state.content_bottom.active = NO;
    [NSLayoutConstraint activateConstraints:@[
        [state.root.view.bottomAnchor constraintEqualToAnchor:state.tab_bar.topAnchor],
        [state.tab_bar.leadingAnchor constraintEqualToAnchor:state.screen.view.leadingAnchor],
        [state.tab_bar.trailingAnchor constraintEqualToAnchor:state.screen.view.trailingAnchor],
        [state.tab_bar.bottomAnchor constraintEqualToAnchor:state.screen.view.safeAreaLayoutGuide.bottomAnchor],
    ]];
    return state.tab_bar;
}

bool IosNativeHost::present_sheet(UIViewController* content, IosSheetOptions options, bool animated) {
    require_main_thread();
    auto presenter = state_->presenter();
    if (!content || content == presenter || content.parentViewController ||
        content.presentingViewController || !presenter.viewIfLoaded.window ||
        presenter.presentedViewController || presenter.isBeingDismissed) return false;
    content.modalPresentationStyle = UIModalPresentationPageSheet;
    UISheetPresentationController* sheet = content.sheetPresentationController;
    if (!sheet) return false;
    sheet.detents = options.medium_detent ? @[
        UISheetPresentationControllerDetent.mediumDetent, UISheetPresentationControllerDetent.largeDetent
    ] : @[UISheetPresentationControllerDetent.largeDetent];
    sheet.prefersGrabberVisible = options.shows_grabber;
    state_->sheet = content;
    state_->sheet_presenting = true;
    const std::weak_ptr<State> weak = state_;
    [presenter presentViewController:content animated:animated completion:^{
        if (auto state = weak.lock()) {
            state->sheet_presenting = false;
            if (state->sheet_dismissal) state->dismiss_sheet(*state->sheet_dismissal);
        } else if (content.presentingViewController) {
            [content dismissViewControllerAnimated:NO completion:nil];
        }
    }];
    return true;
}

void IosNativeHost::dismiss_sheet(bool animated) {
    require_main_thread();
    state_->dismiss_sheet(animated);
}

UISheetPresentationController* IosNativeHost::native_sheet() const {
    require_main_thread();
    auto sheet = state_->sheet;
    return !state_->sheet_dismissal && sheet.presentingViewController ? sheet.sheetPresentationController : nil;
}

void IosNativeHost::haptic(IosHaptic feedback) const {
    require_main_thread();
    switch (feedback) {
    case IosHaptic::Light:
    case IosHaptic::Medium:
    case IosHaptic::Heavy: {
        auto style = UIImpactFeedbackStyleLight;
        if (feedback == IosHaptic::Medium) style = UIImpactFeedbackStyleMedium;
        if (feedback == IosHaptic::Heavy) style = UIImpactFeedbackStyleHeavy;
        [[[UIImpactFeedbackGenerator alloc] initWithStyle:style] impactOccurred];
        break;
    }
    case IosHaptic::Success:
    case IosHaptic::Warning:
    case IosHaptic::Error: {
        auto type = UINotificationFeedbackTypeSuccess;
        if (feedback == IosHaptic::Warning) type = UINotificationFeedbackTypeWarning;
        if (feedback == IosHaptic::Error) type = UINotificationFeedbackTypeError;
        [[UINotificationFeedbackGenerator new] notificationOccurred:type];
        break;
    }
    case IosHaptic::Selection: [[UISelectionFeedbackGenerator new] selectionChanged]; break;
    }
}

void IosNativeHost::set_human_editing(bool editing) {
    require_main_thread();
    state_->human_editing = editing;
}

bool IosNativeHost::human_editing() const {
    require_main_thread();
    return state_->human_editing;
}

bool IosNativeHost::is_human_editing() const {
    require_main_thread();
    return state_->human_editing || editing_input(state_->root.view.window ?: state_->root.view) ||
           std::ranges::any_of(state_->nodes, [](const auto& entry) {
               return entry.second.should_defer(false);
           });
}

bool IosNativeHost::has_marked_text() const {
    require_main_thread();
    return editing_input(state_->root.view.window ?: state_->root.view).markedTextRange != nil ||
           std::ranges::any_of(state_->nodes, [](const auto& entry) {
               return entry.second.input().markedTextRange != nil;
           });
}

std::optional<NodeId> IosNativeHost::focused_editing_node() const {
    require_main_thread();
    for (const auto& [id, node] : state_->nodes) {
        if (node.input() && node.view.isFirstResponder) return id;
    }
    return std::nullopt;
}

void IosNativeHost::end_human_editing() {
    set_human_editing(false);
    flush_deferred_text();
}

void IosNativeHost::flush_deferred_text() {
    require_main_thread();
    state_->flush_deferred_text();
}

size_t IosNativeHost::deferred_text_updates() const {
    require_main_thread();
    return state_->deferred_text.size();
}

bool IosNativeHost::present_confirmation(std::string prompt, std::function<void(bool)> resolution) {
    require_main_thread();
    NSString* message = copy_string(prompt);
    auto presenter = state_->presenter();
    if (auto sheet = state_->sheet; sheet.presentingViewController) presenter = sheet;
    if (state_->confirmation || !presenter.viewIfLoaded.window || presenter.presentedViewController ||
        presenter.isBeingDismissed || !agent_actions_available() || is_human_editing()) {
        if (resolution) resolution(false);
        return false;
    }
    auto alert = [UIAlertController alertControllerWithTitle:@"Agent confirmation" message:message
                                              preferredStyle:UIAlertControllerStyleAlert];
    const std::weak_ptr<State> weak = state_;
    [alert addAction:[UIAlertAction actionWithTitle:@"Deny" style:UIAlertActionStyleCancel
        handler:^(UIAlertAction*) {
            if (auto state = weak.lock()) state->finish_confirmation(false, false);
        }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Allow" style:UIAlertActionStyleDefault
        handler:^(UIAlertAction*) {
            if (auto state = weak.lock()) state->finish_confirmation(true, false);
        }]];
    state_->confirmation = alert;
    state_->confirmation_presenter = presenter;
    state_->confirmation_text = std::move(prompt);
    state_->confirmation_resolution = std::move(resolution);
    state_->confirmation_presenting = true;
    [presenter presentViewController:alert animated:NO completion:^{
        if (auto state = weak.lock()) {
            state->confirmation_presenting = false;
            if (state->confirmation_dismiss_requested) state->dismiss_alert();
        } else {
            [alert.presentingViewController dismissViewControllerAnimated:NO completion:nil];
        }
    }];
    return true;
}

void IosNativeHost::resolve_confirmation(bool approved) {
    require_main_thread();
    state_->finish_confirmation(approved, true);
}

void IosNativeHost::dismiss_confirmation() {
    resolve_confirmation(false);
}

bool IosNativeHost::confirmation_visible() const {
    require_main_thread();
    return !state_->confirmation_dismiss_requested &&
           state_->confirmation.presentingViewController != nil;
}

std::string IosNativeHost::confirmation_prompt() const {
    require_main_thread();
    return state_->confirmation_text;
}

bool IosNativeHost::agent_actions_available() const {
    require_main_thread();
    UIWindowScene* scene = state_->root.view.window.windowScene;
    return scene ? scene.activationState == UISceneActivationStateForegroundActive
                 : UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
}

bool IosNativeHost::set_image(NodeId id, std::span<const std::byte> encoded) {
    require_main_thread();
    auto& node = state_->nodes.at(id);
    if (!node.image) throw std::invalid_argument("image data requires an Image node");
    auto image = apple_common::decode_image(encoded);
    if (!image) return false;
    node.image.image = [UIImage imageWithCGImage:image];
    CGImageRelease(image);
    return true;
}

void IosNativeHost::set_gpu_surface(NodeId id, IOSurfaceRef surface, double contents_scale) {
    require_main_thread();
    auto& node = state_->nodes.at(id);
    if (node.kind != PrimitiveKind::Canvas) throw std::invalid_argument("GpuView requires a Canvas node");
    if (!std::isfinite(contents_scale) || contents_scale <= 0) {
        throw std::invalid_argument("invalid GpuView contents scale");
    }
    const LayerTransaction transaction;
    auto layer = (KovaIosCanvasLayer*)node.view.layer;
    layer.kovaHasSurface = surface != nullptr;
    layer.contentsScale = contents_scale;
    layer.contents = (__bridge ::id)surface;
}

void IosNativeHost::set_spring(NodeId id, float angular_frequency) {
    require_main_thread();
    auto& node = state_->nodes.at(id);
    node.spring.set_frequency(angular_frequency);
    if (angular_frequency == 0 && state_->animating.erase(id)) {
        const LayerTransaction transaction;
        node.apply_transform();
    }
}

bool IosNativeHost::step_animations(double dt_sec) {
    require_main_thread();
    apple_common::CompositeSpring::validate_timestep(dt_sec);
    if (dt_sec == 0) return !state_->animating.empty();
    const LayerTransaction transaction;
    for (auto it = state_->animating.begin(); it != state_->animating.end();) {
        auto& node = state_->nodes.at(*it);
        if (node.spring.step(dt_sec)) ++it;
        else it = state_->animating.erase(it);
        node.apply_transform();
    }
    return !state_->animating.empty();
}

size_t IosNativeHost::node_count() const {
    require_main_thread();
    return state_->nodes.size();
}

ui::Rect IosNativeHost::bounds_of(NodeId id) const {
    require_main_thread();
    return state_->nodes.at(id).bounds;
}

std::string IosNativeHost::text_of(NodeId id) const {
    require_main_thread();
    const auto& node = state_->nodes.at(id);
    if (node.field) return utf8(node.field.text);
    if (node.editor) return utf8(node.editor.text);
    return utf8(node.text);
}

std::string IosNativeHost::accessibility_tree_json() const {
    require_main_thread();
    return apple_common::accessibility_tree_json(state_->root.children, [&](NodeId id) {
        const auto& node = state_->nodes.at(id);
        const auto [x, y, w, h] = node.bounds;
        return apple_common::AccessibilityNode{
            std::string(apple_common::accessibility_role(node.role)), node.name, {x, y, w, h}, node.children, node.accessibility,
        };
    });
}

ui::ShapedText IosNativeHost::measure_text(std::string_view text, uint32_t font_token,
                                          float font_size, float width) {
    return apple_common::measure_text(text, font_token, font_size, width);
}

namespace {

struct UIKitAgentPlatform {
    using Host = IosNativeHost;
    using Options = IosAgentOptions;
    using Handle = IosAgentHandle;
    using Mount = IosAgentMount;
    using State = IosAgentState;
    using Invocation = IosAgentInvocation;
    using Decision = IosAgentDecision;
    using Dispatch = IosAgentDispatch;

    static bool present_prompt(const Options& options) { return options.present_native_prompt; }
    static bool actions_available(const Host* host) { return !host || host->agent_actions_available(); }
};

} // namespace

struct IosAgentBridge::Impl : apple_common::AgentBridge<UIKitAgentPlatform> {};

IosAgentBridge::IosAgentBridge(IosNativeHost* host, IosAgentOptions options)
    : impl_(std::make_unique<Impl>()) {
    impl_->host = host;
    impl_->options = std::move(options);
}

IosAgentBridge::~IosAgentBridge() = default;

IosAgentHandle IosAgentBridge::mount(IosAgentMount binding) {
    return impl_->mount(std::move(binding));
}

bool IosAgentBridge::unmount(IosAgentHandle handle) {
    return impl_->unmount(handle);
}

bool IosAgentBridge::is_live(IosAgentHandle handle) const noexcept {
    return impl_->is_live(handle);
}

void IosAgentBridge::set_host(IosNativeHost* host) noexcept {
    impl_->host = host;
}

void IosAgentBridge::set_options(IosAgentOptions options) {
    impl_->options = std::move(options);
}

std::string IosAgentBridge::snapshot() {
    return impl_->snapshot();
}

std::string IosAgentBridge::query(std::string_view request) {
    return impl_->query(request);
}

std::string IosAgentBridge::act(std::string_view request) {
    require_main_thread();
    return impl_->act(request);
}

} // namespace kova::ui_host
