#include "kova/ui_host/macos_host.hpp"

#include "kova/ui_host/apple_common.hpp"
#include "kova/ui_host/host_node_table.hpp"

#include "../apple_common/agent_bridge.hpp"
#include "kova/ui/paint_color.hpp"
#include "kova/ui/sim_window.hpp"
#include "../../ui/prepared_text_coretext.hpp"

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

@interface KovaAccessibilityElement : NSAccessibilityElement
@property (nonatomic) NSInteger headingLevel;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
@implementation KovaAccessibilityElement
- (NSArray<NSAccessibilityAttributeName>*)accessibilityAttributeNames {
    NSArray* names = [super accessibilityAttributeNames] ?: [NSArray array];
    return self.headingLevel ? [names arrayByAddingObject:@"AXHeadingLevel"] : names;
}
- (id)accessibilityAttributeValue:(NSAccessibilityAttributeName)attribute {
    if (self.headingLevel && [attribute isEqualToString:@"AXHeadingLevel"]) return @(self.headingLevel);
    return [super accessibilityAttributeValue:attribute];
}
@end
#pragma clang diagnostic pop

@interface KovaFlippedView : NSView {
@public
    std::shared_ptr<kova::ui::VirtualAccessibilityScene> accessibilityScene;
    __weak KovaFlippedView* accessibilityRoot;
    kova::ui::NodeId accessibilitySurface;
    NSDictionary<NSString*, KovaAccessibilityElement*>* virtualElements;
}
@end

@implementation KovaFlippedView
- (BOOL)isFlipped { return YES; }

- (NSArray*)accessibilityChildren {
    NSArray* children = [super accessibilityChildren] ?: [NSArray array];
    KovaFlippedView* root = accessibilityRoot ?: self;
    const auto scene = root->accessibilityScene;
    if (!scene) return children;
    try {
        scene->set_active(true);
        if (!scene->contains(accessibilitySurface)) {
            virtualElements = nil;
            return children;
        }
        const auto fragments = scene->project(accessibilitySurface);
        NSMutableArray* result = [children mutableCopy];
        NSMutableDictionary* elements = [NSMutableDictionary dictionaryWithCapacity:fragments.size()];
        for (const auto& fragment : fragments) {
            namespace apple = kova::ui_host::apple_common;
            const auto& descriptor = fragment.descriptor;
            NSString* key = apple::copy_string(descriptor.stable_key);
            if (!key) continue;
            KovaAccessibilityElement* element = virtualElements[key] ?: [KovaAccessibilityElement new];
            element.accessibilityParent = self;
            const auto nativeRole = apple::accessibility_role(descriptor.role);
            if (nativeRole.empty()) continue;
            element.accessibilityElement = YES;
            element.accessibilityRole = apple::copy_string(nativeRole);
            element.accessibilityLabel = apple::copy_string(descriptor.label);
            element.accessibilityValue = apple::copy_string(descriptor.value);
            element.accessibilityRoleDescription = descriptor.metadata.role_description.empty()
                ? nil : apple::copy_string(descriptor.metadata.role_description);
            element.headingLevel = descriptor.metadata.heading_level.value_or(0);
            const auto [x, y, w, h] = fragment.bounds;
            element.accessibilityFrame = NSAccessibilityFrameInView(root, NSMakeRect(x, y, w, h));
            elements[key] = element;
            [result addObject:element];
        }
        virtualElements = elements;
        return result;
    } catch (...) {
        virtualElements = nil;
        return children;
    }
}
@end

namespace {
namespace ui = kova::ui;
using kova::ui::Utf16Range;
const char mounted_node_id = 0;

ui::ModMask input_modifiers(NSEventModifierFlags flags) {
    using kova::view_backend::Modifier;
    return ((flags & NSEventModifierFlagShift) ? Modifier::Shift : 0) |
           ((flags & NSEventModifierFlagControl) ? Modifier::Control : 0) |
           ((flags & NSEventModifierFlagOption) ? Modifier::Alt : 0) |
           ((flags & NSEventModifierFlagCommand) ? Modifier::Meta : 0) |
           ((flags & NSEventModifierFlagCapsLock) ? Modifier::CapsLock : 0);
}

ui::PhysicalKey physical_key(unsigned code) {
    // AppKit virtual key codes (ANSI, ISO and keypad) to HID usages.
    constexpr uint8_t usages[] = {
        4,22,7,9,11,10,29,27,6,25,100,5,20,26,8,21,28,23,
        30,31,32,33,35,34,46,38,36,45,37,39,48,18,24,47,12,19,
        40,15,13,52,14,51,49,54,56,17,16,55,43,44,53,42,0,41,
        231,227,225,57,226,224,229,230,228,0,0,0,108,99,0,85,0,87,0,83,
        0,0,0,84,88,0,86,109,110,103,98,89,90,91,92,93,94,95,111,96,97,
        0,0,0,62,63,64,60,65,61,66,107,68,0,69,0,104,0,105,0,106,
        0,0,73,74,75,76,67,77,59,78,58,80,79,81,82,
    };
    return code < std::size(usages) ? static_cast<ui::PhysicalKey>(usages[code]) : ui::PhysicalKey::Unknown;
}

ui::Key logical_key(NSEvent* event) {
    using enum ui::Key;
    NSString* chars = event.characters;
    if (chars.length == 0) return Unknown;
    if (event.modifierFlags & (NSEventModifierFlagControl | NSEventModifierFlagCommand))
        chars = event.charactersIgnoringModifiers;
    if (chars.length == 0) return Unknown;
    const auto first = [chars characterAtIndex:0];
    switch (first) {
    case '\r': case '\n': case 3: return Enter;
    case '\t': case NSBackTabCharacter: return Tab;
    case 0x1b: return Escape;
    case 8: case 0x7f: return Backspace;
    case NSDeleteFunctionKey: return Delete;
    case NSInsertFunctionKey: return Insert;
    case NSHomeFunctionKey: return Home;
    case NSEndFunctionKey: return End;
    case NSPageUpFunctionKey: return PageUp;
    case NSPageDownFunctionKey: return PageDown;
    case NSLeftArrowFunctionKey: return ArrowLeft;
    case NSRightArrowFunctionKey: return ArrowRight;
    case NSUpArrowFunctionKey: return ArrowUp;
    case NSDownArrowFunctionKey: return ArrowDown;
    default:
        if (first >= NSF1FunctionKey && first <= NSF12FunctionKey)
            return static_cast<ui::Key>(static_cast<uint32_t>(F1) + first - NSF1FunctionKey);
        if (first >= 0xd800 && first <= 0xdbff && chars.length >= 2) {
            const auto second = [chars characterAtIndex:1];
            return static_cast<ui::Key>(CFStringGetLongCharacterForSurrogatePair(first, second));
        }
        return first < 0xf700 || first > 0xf8ff ? static_cast<ui::Key>(first) : Unknown;
    }
}

ui::WheelPhase input_wheel_phase(NSEvent* event) {
    using enum ui::WheelPhase;
    if (event.momentumPhase) return event.momentumPhase == NSEventPhaseEnded ? End : Momentum;
    switch (event.phase) {
    case NSEventPhaseBegan: return Begin;
    case NSEventPhaseChanged: return Update;
    case NSEventPhaseEnded: return End;
    case NSEventPhaseCancelled: return Cancel;
    default: return None;
    }
}



NSPasteboardType transfer_type(std::string_view mime) {
    if (mime == "text/plain") return NSPasteboardTypeString;
    if (mime == "text/html") return NSPasteboardTypeHTML;
    if (mime == "text/tab-separated-values") return NSPasteboardTypeTabularText;
    if (mime == "image/png") return NSPasteboardTypePNG;
    if (mime == "image/jpeg") return @"public.jpeg";
    if (mime == "image/webp") return @"org.webmproject.webp";
    if (mime == ui::kTransferEnvelope) return @"org.kova.transfer-envelope.v1";
    constexpr std::string_view prefix = "application/x-kova-";
    constexpr char hex[] = "0123456789abcdef";
    std::string uti = "org.kova.transfer.";
    for (unsigned char byte : mime.substr(prefix.size())) {
        uti.push_back(hex[byte >> 4]);
        uti.push_back(hex[byte & 15]);
    }
    return [NSString stringWithUTF8String:uti.c_str()];
}

std::string transfer_mime(NSPasteboardType type) {
    if ([type isEqualToString:NSPasteboardTypeString]) return "text/plain";
    if ([type isEqualToString:NSPasteboardTypeHTML]) return "text/html";
    if ([type isEqualToString:NSPasteboardTypeTabularText]) return "text/tab-separated-values";
    if ([type isEqualToString:NSPasteboardTypePNG]) return "image/png";
    if ([type isEqualToString:@"public.jpeg"]) return "image/jpeg";
    if ([type isEqualToString:@"org.webmproject.webp"] || [type isEqualToString:@"public.webp"])
        return "image/webp";
    constexpr std::string_view prefix = "org.kova.transfer.";
    const auto* name = type.UTF8String;
    std::string_view encoded = name ? name : "";
    if (!encoded.starts_with(prefix)) return {};
    encoded.remove_prefix(prefix.size());
    if (encoded.size() % 2 || encoded.size() > 216) return {};
    const auto digit = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        return -1;
    };
    std::string mime = "application/x-kova-";
    for (size_t index = 0; index < encoded.size(); index += 2) {
        const int first = digit(encoded[index]), second = digit(encoded[index + 1]);
        if (first < 0 || second < 0) return {};
        mime.push_back(static_cast<char>((first << 4) | second));
    }
    return mime;
}

NSArray<NSPasteboardItem*>* pasteboard_items(const ui::TransferData& data) {
    const auto envelope = ui::encode_transfer(data);
    if (!envelope || data.empty()) return nil;
    auto* items = [NSMutableArray<NSPasteboardItem*> arrayWithCapacity:data.size()];
    for (const auto& item : data) {
        auto* native = [[NSPasteboardItem alloc] init];
        for (const auto& [mime, bytes] : item.formats) {
            if (![native setData:[NSData dataWithBytes:bytes.data() length:bytes.size()]
                          forType:transfer_type(mime)]) return nil;
        }
        if (items.count == 0 && ![native setData:[NSData dataWithBytes:envelope->data() length:envelope->size()]
                                         forType:transfer_type(ui::kTransferEnvelope)]) return nil;
        [items addObject:native];
    }
    return items;
}

std::optional<ui::TransferData> read_pasteboard(NSPasteboard* pasteboard, bool offer = false) {
    auto* items = pasteboard.pasteboardItems;
    if (items.count > 256) return {};
    if (!offer && items.count) {
        NSData* envelope = [items[0] dataForType:transfer_type(ui::kTransferEnvelope)];
        if (envelope.length) {
            if (auto data = ui::decode_transfer({static_cast<const uint8_t*>(envelope.bytes), envelope.length}))
                return data;
        }
    }
    size_t budget = ui::kMaxTransferBytes;
    ui::TransferData data;
    for (NSPasteboardItem* native in items) {
        ui::TransferItem item;
        for (NSPasteboardType type in native.types) {
            const auto mime = transfer_mime(type);
            if (!ui::transfer_mime_supported(mime) || item.formats.contains(mime)) continue;
            if (item.formats.size() == 64 || budget < mime.size() + 12) return {};
            budget -= mime.size() + 12;
            auto* bytes = offer ? nil : [native dataForType:type];
            if (!offer && !bytes) continue;
            if (bytes.length > budget) return {};
            budget -= bytes.length;
            ui::TransferBytes value;
            if (bytes.length) {
                const auto* start = static_cast<const uint8_t*>(bytes.bytes);
                value.assign(start, start + bytes.length);
            }
            item.formats.emplace(mime, std::move(value));
        }
        if (!item.formats.empty()) data.push_back(std::move(item));
    }
    return data;
}

std::optional<Utf16Range> text_range(NSRange range) {
    constexpr auto limit = std::numeric_limits<uint32_t>::max();
    if (range.location == NSNotFound || range.location > limit ||
        range.length > limit - range.location) return {};
    return Utf16Range{static_cast<uint32_t>(range.location), static_cast<uint32_t>(NSMaxRange(range))};
}

NSRange ns_range(Utf16Range range) {
    return NSMakeRange(range.start, range.end - range.start);
}

std::u16string input_string(id value) {
    NSString* string = [value isKindOfClass:NSAttributedString.class] ? [value string] : value;
    std::u16string text(string.length, u'\0');
    [string getCharacters:reinterpret_cast<unichar*>(text.data()) range:NSMakeRange(0, string.length)];
    return text;
}

NSAttributedString* attributed_text(std::u16string_view text) {
    NSString* string = [[NSString alloc] initWithCharacters:
        reinterpret_cast<const unichar*>(text.data()) length:text.size()];
    return [[NSAttributedString alloc] initWithString:string];
}

NSRect host_rect(NSView* root, kova::ui::Rect rect) {
    const auto bounds = root.bounds;
    const auto y = root.flipped ? NSMinY(bounds) + rect.y : NSMaxY(bounds) - rect.y - rect.h;
    return NSMakeRect(NSMinX(bounds) + rect.x, y, rect.w, rect.h);
}
} // namespace

@interface KovaInputRoot : KovaFlippedView<NSDraggingSource> {
@public
    std::weak_ptr<kova::ui::SimWindow> inputScene;
    std::weak_ptr<kova::ui::SimWindow> dropScene;
    NSArray<NSPasteboardItem*>* pendingDrag;
    id monitor;
    id resignObserver;
    NSTrackingArea* tracking;
    NSPoint lastPoint;
    BOOL cursorOverridden;
}
- (NSEvent*)routeInput:(NSEvent*)event;
- (void)refreshInputCursor;
@end

@implementation KovaInputRoot
- (void)dealloc {
    if (monitor) [NSEvent removeMonitor:monitor];
    if (resignObserver) [NSNotificationCenter.defaultCenter removeObserver:resignObserver];
}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (tracking) [self removeTrackingArea:tracking];
    tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
        options:NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingCursorUpdate | NSTrackingActiveInKeyWindow |
                NSTrackingInVisibleRect owner:self userInfo:nil];
    [self addTrackingArea:tracking];
}
- (void)refreshInputCursor {
    if (!self.window || !self.window.keyWindow) return;
    const auto point = [self convertPoint:self.window.mouseLocationOutsideOfEventStream fromView:nil];
    const auto scene = inputScene.lock();
    const bool over = NSPointInRect(point, self.visibleRect);
    const auto style = scene && (over || scene->has_pointer_capture())
        ? scene->cursor_at(static_cast<float>(point.x), static_cast<float>(point.y)) : ui::CursorStyle::Auto;
    using enum ui::CursorStyle;
    NSCursor* cursor = nil;
    switch (style) {
    case Auto: break;
    case Default: cursor = NSCursor.arrowCursor; break;
    case IBeam: cursor = NSCursor.IBeamCursor; break;
    case Pointer: cursor = NSCursor.pointingHandCursor; break;
    case Crosshair: cursor = NSCursor.crosshairCursor; break;
    case ResizeEW: cursor = NSCursor.resizeLeftRightCursor; break;
    case ResizeNS: cursor = NSCursor.resizeUpDownCursor; break;
    case Grab: cursor = NSCursor.openHandCursor; break;
    case Grabbing: cursor = NSCursor.closedHandCursor; break;
    case NotAllowed: cursor = NSCursor.operationNotAllowedCursor; break;
    }
    if (!cursor && cursorOverridden && over) {
        const auto parent_point = [self.superview convertPoint:point fromView:self];
        auto* hit = [self hitTest:parent_point];
        cursor = [hit isKindOfClass:NSTextField.class] && ((NSTextField*)hit).isSelectable
            ? NSCursor.IBeamCursor : NSCursor.arrowCursor;
    }
    if (!cursor && cursorOverridden) cursor = NSCursor.arrowCursor;
    cursorOverridden = style != Auto;
    [cursor set];
}
- (void)cursorUpdate:(NSEvent*)event {
    [super cursorUpdate:event];
    [self refreshInputCursor];
}
- (NSDragOperation)sendDrop:(id<NSDraggingInfo>)drag phase:(ui::DropPhase)phase {
    const auto scene = dropScene.lock();
    if (!scene) return NSDragOperationNone;
    const auto point = [self convertPoint:drag.draggingLocation fromView:nil];
    try {
        auto items = phase == ui::DropPhase::Leave ? std::optional(ui::TransferData{})
            : read_pasteboard(drag.draggingPasteboard, phase == ui::DropPhase::Hover);
        if (!items || (phase == ui::DropPhase::Drop && items->empty())) return NSDragOperationNone;
        const auto accepted = scene->drop_event({float(point.x), float(point.y), phase, std::move(*items)});
        return accepted && (drag.draggingSourceOperationMask & NSDragOperationCopy)
            ? NSDragOperationCopy : NSDragOperationNone;
    } catch (...) { return NSDragOperationNone; }
}
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)drag {
    return [self sendDrop:drag phase:ui::DropPhase::Hover];
}
- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)drag {
    return [self sendDrop:drag phase:ui::DropPhase::Hover];
}
- (void)draggingExited:(id<NSDraggingInfo>)drag { [self sendDrop:drag phase:ui::DropPhase::Leave]; }
- (BOOL)performDragOperation:(id<NSDraggingInfo>)drag {
    return [self sendDrop:drag phase:ui::DropPhase::Drop] != NSDragOperationNone;
}
- (NSDragOperation)draggingSession:(NSDraggingSession*)session sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    return NSDragOperationCopy;
}
- (BOOL)startPendingDrag:(NSEvent*)event {
    if (!pendingDrag || event.type != NSEventTypeLeftMouseDragged) return NO;
    auto* items = [NSMutableArray<NSDraggingItem*> arrayWithCapacity:pendingDrag.count];
    const auto point = [self convertPoint:event.locationInWindow fromView:nil];
    auto* image = [[NSImage alloc] initWithSize:NSMakeSize(1, 1)];
    for (NSPasteboardItem* writer in pendingDrag) {
        auto* item = [[NSDraggingItem alloc] initWithPasteboardWriter:writer];
        [item setDraggingFrame:NSMakeRect(point.x, point.y, 1, 1) contents:image];
        [items addObject:item];
    }
    pendingDrag = nil;
    if (const auto scene = inputScene.lock(); scene && scene->has_pointer_capture())
        scene->pointer_event({ui::PointerKind::Cancel, float(point.x), float(point.y)});
    return [self beginDraggingSessionWithItems:items event:event source:self] != nil;
}
- (NSEvent*)routeInput:(NSEvent*)event {
    const auto scene = inputScene.lock();
    if (!self.window || event.window != self.window) return event;
    if (!scene && pendingDrag && event.type == NSEventTypeLeftMouseDragged)
        return [self startPendingDrag:event] ? nil : event;
    if (!scene) return event;
    const auto mods = input_modifiers(event.modifierFlags);
    const auto time = static_cast<uint64_t>(event.timestamp * 1000);
    if (event.type == NSEventTypeKeyDown) {
        id responder = self.window.firstResponder;
        if ([responder isKindOfClass:NSTextView.class] && ((NSTextView*)responder).isFieldEditor)
            responder = ((NSTextView*)responder).delegate;
        ui::NodeId focus = ui::kNoNode;
        if (responder != self.window) {
            if (![responder isKindOfClass:NSView.class] || ![(NSView*)responder isDescendantOf:self])
                return event;
            for (auto* view = (NSView*)responder; view != self; view = view.superview) {
                auto* id = (NSNumber*)objc_getAssociatedObject(view, &mounted_node_id);
                if (id) { focus = id.unsignedIntValue; break; }
            }
        }
        return scene->key_event({logical_key(event), physical_key(event.keyCode), mods,
                                 bool(event.isARepeat), time}, false, focus) ? nil : event;
    }
    const auto point = [self convertPoint:event.locationInWindow fromView:nil];
    if (!scene->has_pointer_capture() && !NSPointInRect(point, self.visibleRect) &&
        event.type != NSEventTypeMouseExited) return event;
    if ((event.type == NSEventTypeMouseEntered || event.type == NSEventTypeMouseExited) &&
        event.trackingArea != tracking) return event;
    lastPoint = point;
    const auto x = static_cast<float>(point.x);
    const auto y = static_cast<float>(point.y);
    if (event.type == NSEventTypeScrollWheel)
        return scene->wheel_event(x, y, {static_cast<float>(-event.scrollingDeltaX),
            static_cast<float>(-event.scrollingDeltaY), bool(event.hasPreciseScrollingDeltas),
            input_wheel_phase(event), mods}) ? nil : event;

    using enum ui::PointerKind;
    ui::PointerKind kind;
    switch (event.type) {
    case NSEventTypeLeftMouseDown: case NSEventTypeRightMouseDown: case NSEventTypeOtherMouseDown:
        kind = Down; break;
    case NSEventTypeLeftMouseUp: case NSEventTypeRightMouseUp: case NSEventTypeOtherMouseUp:
        kind = Up; break;
    case NSEventTypeMouseMoved: case NSEventTypeLeftMouseDragged: case NSEventTypeRightMouseDragged:
    case NSEventTypeOtherMouseDragged: kind = Move; break;
    case NSEventTypeMouseEntered: kind = Enter; break;
    case NSEventTypeMouseExited: kind = Leave; break;
    default: return event;
    }
    constexpr ui::PointerButton buttons[] = {ui::PointerButton::Primary, ui::PointerButton::Secondary,
        ui::PointerButton::Middle, ui::PointerButton::Back, ui::PointerButton::Forward};
    const bool button_event = kind == Down || kind == Up;
    const auto button = button_event && event.buttonNumber >= 0 && event.buttonNumber < std::size(buttons)
        ? buttons[event.buttonNumber] : ui::PointerButton::None;
    const auto clicks = button_event ? static_cast<uint8_t>(std::clamp<NSInteger>(event.clickCount, 0, 255)) : 0;
    const bool handled = scene->pointer_event({kind, x, y, button, static_cast<uint8_t>(clicks), mods, time});
    const bool menu = kind == Down && (button == ui::PointerButton::Secondary ||
        (button == ui::PointerButton::Primary && (mods & kova::view_backend::Modifier::Control)));
    return [self startPendingDrag:event] || (menu && scene->context_menu(x, y)) || handled ? nil : event;
}
@end

@interface KovaTextInputView : KovaFlippedView<NSTextInputClient> {
@public
    std::shared_ptr<const kova::ui::TextInputClient> client;
    __weak NSView* hostRoot;
}
- (BOOL)showTextDefinition:(kova::ui::Utf16Range)range;
@end

@implementation KovaTextInputView
- (BOOL)acceptsFirstResponder { return bool(client); }
- (void)mouseDown:(NSEvent*)event {
    if (client) [self.window makeFirstResponder:self];
    [super mouseDown:event];
}
- (BOOL)resignFirstResponder {
    const auto active = client;
    if (active && active->cancel_composition()) [self.inputContext discardMarkedText];
    return [super resignFirstResponder];
}
- (void)keyDown:(NSEvent*)event {
    if (client) [self interpretKeyEvents:@[event]];
    else [super keyDown:event];
}
- (void)insertText:(id)value replacementRange:(NSRange)range {
    const auto active = client;
    if (active && (range.location == NSNotFound || text_range(range))) {
        active->replace_text(text_range(range), input_string(value));
        [self.inputContext invalidateCharacterCoordinates];
    }
}
- (void)setMarkedText:(id)value selectedRange:(NSRange)selected replacementRange:(NSRange)range {
    const auto active = client;
    if (!active || (range.location != NSNotFound && !text_range(range))) return;
    const auto text = input_string(value);
    if (text.size() > std::numeric_limits<uint32_t>::max()) return;
    const auto end = static_cast<uint32_t>(text.size());
    const auto local = text_range(selected).value_or(kova::ui::Utf16Range{end, end});
    active->set_marked_text(text_range(range), text, {std::min(local.start, end), std::min(local.end, end)});
    [self.inputContext invalidateCharacterCoordinates];
}
- (void)unmarkText {
    const auto active = client;
    if (active && active->composing()) active->unmark_text();
    [self.inputContext invalidateCharacterCoordinates];
}
- (void)doCommandBySelector:(SEL)selector {
    const auto active = client;
    if (!active) return;
    if (selector == @selector(insertNewline:)) active->insert_newline();
    else if (selector == @selector(deleteBackward:)) active->delete_backward();
    else if (selector == @selector(deleteForward:)) active->delete_forward();
    else if (selector == @selector(cancelOperation:) && active->cancel_composition()) {
        [self.inputContext discardMarkedText];
    } else {
        [self.nextResponder tryToPerform:selector with:self];
        return;
    }
    [self.inputContext invalidateCharacterCoordinates];
}
- (NSRange)selectedRange { return client ? ns_range(client->selection().range()) : NSMakeRange(NSNotFound, 0); }
- (NSRange)markedRange {
    const auto mark = client ? client->marked_range() : std::nullopt;
    return mark && mark->start < mark->end ? ns_range(*mark) : NSMakeRange(NSNotFound, 0);
}
- (BOOL)hasMarkedText { return self.markedRange.location != NSNotFound; }
- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText { return [NSArray array]; }
- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRangePointer)actual {
    const auto requested = text_range(range);
    if (actual) *actual = NSMakeRange(NSNotFound, 0);
    if (!client || !requested) return nil;
    const auto text = client->text_for_range(*requested);
    if (text.empty() && range.length != 0) return nil;
    if (actual) *actual = NSMakeRange(range.location, text.size());
    return attributed_text(text);
}
- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actual {
    const auto requested = text_range(range);
    if (actual) *actual = NSMakeRange(NSNotFound, 0);
    const auto active = client;
    NSWindow* window = self.window;
    NSView* root = hostRoot;
    if (!active || !requested || !window || root.window != window) return NSZeroRect;
    const auto bounds = active->bounds_for_range(*requested);
    if (!bounds || client != active || self.window != window) return NSZeroRect;
    if (actual) *actual = range;
    return [window convertRectToScreen:[root convertRect:host_rect(root, *bounds) toView:nil]];
}
- (NSUInteger)characterIndexForPoint:(NSPoint)point {
    const auto active = client;
    NSWindow* window = self.window;
    NSView* root = hostRoot;
    if (!active || !window || root.window != window) return NSNotFound;
    const auto local = [root convertPoint:[window convertPointFromScreen:point] fromView:nil];
    const auto bounds = root.bounds;
    const auto index = active->character_index_at({
        static_cast<float>(local.x - NSMinX(bounds)),
        static_cast<float>(root.flipped ? local.y - NSMinY(bounds) : NSMaxY(bounds) - local.y)});
    return index && client == active && self.window == window ? static_cast<NSUInteger>(*index) : NSNotFound;
}
- (BOOL)showTextDefinition:(kova::ui::Utf16Range)range {
    const auto active = client;
    NSWindow* window = self.window;
    NSView* root = hostRoot;
    if (!active || !window || root.window != window || range.start >= range.end) return NO;
    const auto text = active->text_for_range(range);
    if (text.empty() || client != active || self.window != window) return NO;
    const auto rect = active->bounds_for_range(range);
    if (!rect || client != active || self.window != window) return NO;
    const auto anchor = host_rect(root, *rect);
    const auto baseline = NSMakePoint(NSMinX(anchor), root.flipped ? NSMaxY(anchor) : NSMinY(anchor));
    [self showDefinitionForAttributedString:attributed_text(text)
                                    atPoint:[self convertPoint:baseline fromView:root]];
    return YES;
}
- (void)quickLookWithEvent:(NSEvent*)event {
    const auto active = client;
    NSWindow* window = self.window;
    if (active && window) {
        const auto point = [window convertPointToScreen:event.locationInWindow];
        const auto index = [self characterIndexForPoint:point];
        if (client != active || self.window != window) return;
        if (index != NSNotFound) {
            const auto selected = active->selection().range();
            if (client != active || self.window != window) return;
            if (index >= selected.start && index < selected.end && [self showTextDefinition:selected]) return;
            if (client != active || self.window != window) return;
            constexpr uint32_t context = 64;
            const auto offset = static_cast<uint32_t>(index);
            const auto start = offset > context ? offset - context : 0;
            const auto end = offset + std::min(context, std::numeric_limits<uint32_t>::max() - offset);
            const auto text = active->text_for_range({start, end});
            if (client != active || self.window != window) return;
            if (offset - start < text.size()) {
                auto word = [attributed_text(text) doubleClickAtIndex:offset - start];
                if (word.location != NSNotFound) {
                    word.location += start;
                    if (auto range = text_range(word); range && [self showTextDefinition:*range]) return;
                }
            }
        }
    }
    [super quickLookWithEvent:event];
}
@end

@interface KovaPreparedLabel : NSTextField {
@public
    kova::ui::PreparedTextHandle prepared;
    std::vector<kova::ui::TextSpanRun> textSpans;
    uint32_t fontToken;
    CGFloat fontSize;
    NSPoint textOrigin;
}
@end
@implementation KovaPreparedLabel
- (BOOL)isFlipped { return YES; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (!textSpans.empty() && self.stringValue.length > 0) {
        CGContextRef context = NSGraphicsContext.currentContext.CGContext;
        CGSize frameSize = self.bounds.size;
        frameSize.width = std::max<CGFloat>(1, frameSize.width - textOrigin.x);
        frameSize.height = std::max<CGFloat>(1, frameSize.height - textOrigin.y);
        CTFrameRef frame = kova::ui_host::apple_common::create_styled_text_frame(
            self.stringValue, fontToken, fontSize > 0 ? fontSize : 14,
            (self.textColor ?: NSColor.labelColor).CGColor, textSpans, frameSize);
        CGContextSaveGState(context);
        CGContextClipToRect(context, NSRectToCGRect(self.bounds));
        CGContextSetTextMatrix(context, CGAffineTransformIdentity);
        CGContextTranslateCTM(context, textOrigin.x, textOrigin.y + frameSize.height);
        CGContextScaleCTM(context, 1, -1);
        kova::ui_host::apple_common::draw_styled_text_frame(context, frame, self.stringValue, textSpans);
        CGContextRestoreGState(context);
        CFRelease(frame);
        return;
    }
    if (!prepared || prepared->format != kova::ui::PreparedTextFormat::CoreText ||
        !prepared->platform_runs) return;
    const auto& lines = *static_cast<const kova::ui::CoreTextLines*>(prepared->platform_runs.get());
    CGContextRef context = NSGraphicsContext.currentContext.CGContext;
    CGContextSaveGState(context);
    CGContextClipToRect(context, NSRectToCGRect(self.bounds));
    CGContextTranslateCTM(context, textOrigin.x, textOrigin.y);
    CGContextScaleCTM(context, 1, -1);
    CGContextSetTextMatrix(context, CGAffineTransformIdentity);
    CGContextSetFillColorWithColor(context, (self.textColor ?: NSColor.labelColor).CGColor);
    for (const auto& line : lines) {
        CGContextSetTextPosition(context, 0, -line.baseline);
        CTLineDraw(static_cast<CTLineRef>(line.line.get()), context);
    }
    CGContextRestoreGState(context);
}
@end

@interface KovaGpuSurfaceView : KovaFlippedView
@end
@implementation KovaGpuSurfaceView
- (NSView*)hitTest:(NSPoint)point {
    (void)point;
    return nil;
}
@end

@interface KovaDisplayTarget : NSObject
@property (nonatomic, copy) void (^tick)(void);
- (void)displayTick:(id)sender;
@end
@implementation KovaDisplayTarget
- (void)displayTick:(id)sender {
    (void)sender;
    if (self.tick) self.tick();
}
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
- (NSView*)hitTest:(NSPoint)point {
    (void)point;
    return nil;
}
@end

@interface KovaPanel : NSPanel
@property (nonatomic, assign) BOOL kovaNonActivating;
@end
@implementation KovaPanel
- (BOOL)canBecomeKeyWindow {
    return !self.kovaNonActivating && [super canBecomeKeyWindow];
}
- (BOOL)canBecomeMainWindow {
    return NO;
}
@end

@interface KovaConfirmationTarget : NSObject
@property (nonatomic, copy, nullable) void (^resolution)(BOOL approved);
- (void)approve:(id)sender;
- (void)deny:(id)sender;
@end
@implementation KovaConfirmationTarget
- (void)approve:(id)sender {
    (void)sender;
    void (^completion)(BOOL) = self.resolution;
    self.resolution = nil;
    if (completion) completion(YES);
}
- (void)deny:(id)sender {
    (void)sender;
    void (^completion)(BOOL) = self.resolution;
    self.resolution = nil;
    if (completion) completion(NO);
}
@end

namespace kova::ui_host {
namespace {

using ui::Composite;
using ui::NodeId;
using ui::PrimitiveKind;
using ui::Role;
using ui::kNoNode;

using apple_common::copy_string;
using apple_common::create_font;
using apple_common::utf8;

void require_main_thread() {
    if (![NSThread isMainThread]) throw std::logic_error("AppKit host requires the main thread");
}

class LayerTransaction {
public:
    LayerTransaction() {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
    }
    ~LayerTransaction() { [CATransaction commit]; }
};

NSColor* rgba(uint32_t color) {
    constexpr CGFloat byte = 1.0 / 255;
    const auto rgba = ui::rgba8_from_rrggbbaa(color);
    return [NSColor colorWithSRGBRed:rgba.r * byte
                               green:rgba.g * byte
                                blue:rgba.b * byte
                               alpha:rgba.a * byte];
}

NSView* make_view(PrimitiveKind kind) {
    switch (kind) {
    case PrimitiveKind::View:
    case PrimitiveKind::Canvas:
        return [[KovaTextInputView alloc] initWithFrame:NSZeroRect];
    case PrimitiveKind::Overlay:
        return [[KovaFlippedView alloc] initWithFrame:NSZeroRect];
    case PrimitiveKind::Text: {
        KovaPreparedLabel* label = [[KovaPreparedLabel alloc] initWithFrame:NSZeroRect];
        label.bordered = NO;
        label.bezeled = NO;
        label.drawsBackground = NO;
        label.editable = NO;
        label.selectable = NO;
        return label;
    }
    case PrimitiveKind::Image:
        return [[KovaImageView alloc] initWithFrame:NSZeroRect];
    case PrimitiveKind::Scroll:
    case PrimitiveKind::VirtualList: {
        NSScrollView* scroll = [[KovaScrollView alloc] initWithFrame:NSZeroRect];
        scroll.drawsBackground = NO;
        scroll.scrollerStyle = NSScrollerStyleOverlay;
        scroll.hasVerticalScroller = YES;
        scroll.hasHorizontalScroller = YES;
        scroll.documentView = [[KovaFlippedView alloc] initWithFrame:NSZeroRect];
        return scroll;
    }
    case PrimitiveKind::Input: {
        NSTextField* field = [[NSTextField alloc] initWithFrame:NSZeroRect];
        // Kova paints the field chrome. AppKit's bezel tracks clip visibility
        // and can invalidate its internal layout during a scroll.
        field.bordered = NO;
        field.bezeled = NO;
        field.drawsBackground = NO;
        field.editable = YES;
        field.selectable = YES;
        field.usesSingleLineMode = YES;
        return field;
    }
    }
    throw std::invalid_argument("unknown UI primitive");
}

NSVisualEffectMaterial material(uint32_t backdrop) {
    // MacBackdrop in x/ui/platform.kova.
    switch (backdrop) {
    case 1: return NSVisualEffectMaterialHeaderView;
    case 2: return NSVisualEffectMaterialSidebar;
    case 3: return NSVisualEffectMaterialHUDWindow;
    default: throw std::invalid_argument("unknown macOS backdrop");
    }
}

struct MacGpuSurface final : ui::GpuSurface {
    explicit MacGpuSurface(IOSurfaceRef surface) : surface(surface) {
        CFRetain(surface);
        IOSurfaceIncrementUseCount(surface);
    }
    ~MacGpuSurface() override {
        IOSurfaceDecrementUseCount(surface);
        CFRelease(surface);
    }
    IOSurfaceRef const surface;
};

struct GpuMount {
    std::shared_ptr<ui::GpuViewHost> host;
    NSView* view = nil;
    std::shared_ptr<const ui::GpuSurface> presented;

    ~GpuMount() {
        [view removeFromSuperview];
        view.layer.contents = nil;
        host->shutdown();
    }

    bool present() {
        const NSSize size = view.bounds.size;
        const auto viewport = ui::GpuViewport::from_logical(
            size.width, size.height, view.window ? view.window.backingScaleFactor : 1);
        host->resize(viewport);
        auto frame = host->take_frame();
        if (!frame) return false;
        const auto* surface = dynamic_cast<const MacGpuSurface*>(frame->surface.get());
        if (!surface || IOSurfaceGetWidth(surface->surface) != viewport.pixel_width ||
            IOSurfaceGetHeight(surface->surface) != viewport.pixel_height) return false;
        view.layer.contentsScale = viewport.scale;
        view.layer.contents = (__bridge id)surface->surface;
        presented = std::move(frame->surface);
        return true;
    }
};

struct Node {
    NSView* view = nil;
    NSScrollView* scroll = nil;
    NSTextField* field = nil;
    NSVisualEffectView* backdrop = nil;
    NSString* text = @"";
    NodeId parent = kNoNode;
    std::vector<NodeId> children;
    PrimitiveKind kind = PrimitiveKind::View;
    uint32_t text_color = 0, paint_order = 0;
    KovaMountText text_spec{};
    float legacy_width = -1;
    bool legacy_text = false;
    Role role = Role::None;
    ui::AccessibilityMetadata accessibility;
    apple_common::CompositeSpring spring;

    NSView* child_container() const { return scroll ? scroll.documentView : view; }

    void set_repaint_boundary(bool enabled) {
        // Keep the backing layer available for direct paint/composite writes.
        // A boundary redraws its view contents on explicit display requests.
        const auto policy = enabled ? NSViewLayerContentsRedrawOnSetNeedsDisplay
                                    : NSViewLayerContentsRedrawDuringViewResize;
        if (view.layerContentsRedrawPolicy != policy) {
            view.layerContentsRedrawPolicy = policy;
            view.needsDisplay = YES;
        }
    }

    void set_bounds(const KovaMountBounds& bounds) {
        const auto [x, y, w, h] = bounds.rect;
        const NSRect frame = NSMakeRect(x, y, w, h);
        if (!NSEqualRects(view.frame, frame)) {
            const bool resized = !NSEqualSizes(view.frame.size, frame.size);
            view.frame = frame;
            // AppKit resets the backing layer transform when it moves the view.
            apply_transform();
            if (resized && view.layerContentsRedrawPolicy == NSViewLayerContentsRedrawOnSetNeedsDisplay) {
                view.needsDisplay = YES;
            }
        }
        view.layer.borderWidth = bounds.border_width;
    }

    void set_paint(const ui::Paint& paint) {
        if (paint.backdrop != 0) {
            auto backdrop_material = material(paint.backdrop);
            if (!backdrop) {
                backdrop = [[KovaBackdropView alloc] initWithFrame:view.bounds];
                backdrop.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
                backdrop.blendingMode = NSVisualEffectBlendingModeWithinWindow;
                backdrop.accessibilityElement = NO;
                [view addSubview:backdrop positioned:NSWindowBelow relativeTo:nil];
            }
            backdrop.material = backdrop_material;
        } else if (backdrop) {
            [backdrop removeFromSuperview];
            backdrop = nil;
        }
        CALayer* layer = view.layer;
        layer.backgroundColor = rgba(paint.bg).CGColor;
        layer.borderColor = rgba(paint.border_color).CGColor;
        layer.cornerRadius = std::max(0.0f, paint.radius);
        // ShadowToken.None, Sm, Md, and Lg in x/ui/style.kova.
        static constexpr float shadow_opacities[] = {0, 0.16f, 0.22f, 0.28f};
        static constexpr CGFloat shadow_radii[] = {0, 2, 5, 10};
        static constexpr CGFloat shadow_offsets[] = {0, 1, 3, 6};
        const auto shadow = paint.shadow < std::size(shadow_opacities) ? paint.shadow : 0;
        layer.shadowOpacity = shadow_opacities[shadow];
        layer.shadowRadius = shadow_radii[shadow];
        layer.shadowOffset = CGSizeMake(0, shadow_offsets[shadow]);
        if (field && text_color != paint.color) {
            field.textColor = paint.color ? rgba(paint.color) : NSColor.labelColor;
            text_color = paint.color;
        }
    }

    void set_text(NSString* string, const KovaMountText& spec, ui::PreparedTextHandle prepared) {
        if (kind != PrimitiveKind::Text) {
            set_text(string, spec.font_token, spec.font_size);
            return;
        }
        auto* label = (KovaPreparedLabel*)field;
        label.stringValue = string;
        label->textOrigin = NSMakePoint(spec.origin_x, spec.origin_y);
        label->fontToken = spec.font_token | (spec.tabular_nums ? apple_common::tabular_nums : 0);
        label->fontSize = spec.font_size;
        legacy_text = !prepared || prepared->format != ui::PreparedTextFormat::CoreText;
        legacy_width = -1;
        text_spec = spec;
        label->prepared = std::move(prepared);
        label.needsDisplay = YES;
    }

    void set_text_spans(std::vector<ui::TextSpanRun> spans) {
        if (kind != PrimitiveKind::Text) return;
        auto* label = (KovaPreparedLabel*)field;
        label->textSpans = std::move(spans);
        label.needsDisplay = YES;
    }

    void sync_legacy_text() {
        if (!legacy_text) return;
        auto* label = (KovaPreparedLabel*)field;
        const float width = std::max<CGFloat>(0, label.bounds.size.width - 2 * label.layer.borderWidth);
        if (width == legacy_width) return;
        const bool tabular_nums = text_spec.tabular_nums ||
            (text_spec.font_token & ~apple_common::tabular_nums) ==
                static_cast<uint32_t>(ui::FontToken::TabularNums) ||
            (text_spec.font_token & apple_common::tabular_nums) != 0;
        label->prepared = ui::prepare_native_text(
            utf8(label.stringValue), text_spec.font_token & ~apple_common::tabular_nums,
            text_spec.font_size, width, tabular_nums ? ui::FontVariantNumeric::TabularNums
                                                     : ui::FontVariantNumeric::Normal);
        legacy_width = width;
        label.needsDisplay = YES;
    }

    void set_text(NSString* string, uint32_t font_token, float font_size) {
        if (field) {
            const bool tabular_nums = (font_token & apple_common::tabular_nums) != 0 ||
                (font_token & ~apple_common::tabular_nums) ==
                    static_cast<uint32_t>(ui::FontToken::TabularNums);
            NSFont* font = CFBridgingRelease(ui::create_coretext_font(
                font_token & ~apple_common::tabular_nums, font_size,
                tabular_nums ? ui::FontVariantNumeric::TabularNums : ui::FontVariantNumeric::Normal));
            if (![field.font isEqual:font]) field.font = font;
            if (![field.stringValue isEqualToString:string]) field.stringValue = string;
        } else {
            text = string;
        }
    }

    bool set_target(Composite value) {
        const bool animating = spring.set_target(value);
        apply_scroll();
        if (!animating) apply_transform();
        return animating;
    }

    void apply_transform() const {
        CALayer* layer = view.layer;
        const auto [a, b, c, d, tx, ty, opacity] = spring.sample();
        // AppKit's backing layer uses a top-left anchor for flipped views.
        layer.transform = CATransform3DMakeAffineTransform(CGAffineTransformMake(a, b, c, d, tx, ty));
        layer.opacity = static_cast<float>(opacity);
        if (role == Role::TabPanel) view.hidden = layer.opacity == 0;
    }

    void apply_scroll() const {
        NSClipView* clip = scroll.contentView;
        const NSPoint origin = NSMakePoint(spring.target().scroll_x, spring.target().scroll_y);
        if (clip && !NSEqualPoints(clip.bounds.origin, origin)) {
            clip.boundsOrigin = origin;
        }
    }
};

NSTextView* active_text_editor(NSWindow* window) {
    if (!window) return nil;
    NSResponder* responder = window.firstResponder;
    if ([responder isKindOfClass:NSTextView.class]) return (NSTextView*)responder;
    if ([responder isKindOfClass:NSTextField.class]) {
        return (NSTextView*)((NSTextField*)responder).currentEditor;
    }
    return nil;
}

bool node_is_editing(const Node& node) {
    if (!node.field) return false;
    if (node.field.currentEditor != nil) return true;
    return node.view.window != nil && node.view.window.firstResponder == node.field;
}

KovaTextInputView* text_input_view(NSResponder* responder) {
    return [responder isKindOfClass:KovaTextInputView.class] ? (KovaTextInputView*)responder : nil;
}

} // namespace

struct MacOsNativeHost::State {
    ui::HatchRegistry hatches;
    std::unordered_map<NodeId, ui::Hatch<ui::AppKitView>> hatch_keys;
    std::unordered_map<NodeId, std::unique_ptr<GpuMount>> gpu_mounts;
    CADisplayLink* display_link = nil;
    NSTimer* display_timer = nil;

    void update_display_link(MacOsNativeHost* host) {
        if (gpu_mounts.empty()) {
            [display_link invalidate];
            [display_timer invalidate];
            display_link = nil;
            display_timer = nil;
        } else if (!display_link && !display_timer) {
            KovaDisplayTarget* target = [KovaDisplayTarget new];
            target.tick = ^{ host->present_gpu_frames(); };
            if (@available(macOS 14.0, *)) {
                display_link = [root.view displayLinkWithTarget:target selector:@selector(displayTick:)];
                [display_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
            } else {
                display_timer = [NSTimer timerWithTimeInterval:1.0 / 60 target:target
                    selector:@selector(displayTick:) userInfo:nil repeats:YES];
                [NSRunLoop.mainRunLoop addTimer:display_timer forMode:NSRunLoopCommonModes];
            }
        }
    }

    struct DeferredText {
        std::string text;
        uint32_t font_token = 0;
        float font_size = 14;
    };

    explicit State(MacOsHostOptions value) : options(std::move(value)) {}

    MacOsHostOptions options;
    Node root;
    HostPagedNodeMap<Node> nodes;
    std::unordered_set<NodeId> animating;
    bool human_editing = false;
    std::unordered_map<NodeId, DeferredText> deferred_text;
    KovaPanel* panel = nil;
    bool panel_non_activating = true;
    KovaPanel* confirmation_panel = nil;
    KovaConfirmationTarget* confirmation_target = nil;
    std::function<void(bool)> confirmation_resolution;
    std::string confirmation_text;

    Node& get(NodeId id) { return id == kNoNode ? root : nodes.at(id); }

    NSWindow* human_window() const {
        NSWindow* window = [NSApp keyWindow];
        if (window && window != confirmation_panel) return window;
        window = root.view.window;
        if (window && window != panel && window != confirmation_panel) return window;
        window = [NSApp mainWindow];
        if (window && window != confirmation_panel) return window;
        const auto has_text_responder = [](NSWindow* candidate) {
            NSResponder* responder = candidate.firstResponder;
            if ([responder isKindOfClass:NSTextView.class]) return true;
            if (auto* view = text_input_view(responder); view && view->client) return true;
            if (![responder isKindOfClass:NSTextField.class]) return false;
            NSTextField* field = (NSTextField*)responder;
            return field.editable || field.currentEditor != nil;
        };
        for (NSWindow* candidate in [NSApp windows]) {
            if (candidate != panel && candidate != confirmation_panel &&
                has_text_responder(candidate)) return candidate;
        }
        return root.view.window == confirmation_panel ? nil : root.view.window;
    }

    bool is_editing(NodeId id) const {
        if (id == kNoNode) return false;
        const auto found = nodes.find(id);
        return found != nodes.end() && node_is_editing(found->second);
    }

    void refresh_text_input_geometry() const {
        auto* view = text_input_view(human_window().firstResponder);
        if (view && view->client) [view.inputContext invalidateCharacterCoordinates];
    }

    void flush_deferred_text() {
        if (deferred_text.empty()) return;
        @autoreleasepool {
            const LayerTransaction transaction;
            for (auto it = deferred_text.begin(); it != deferred_text.end();) {
                const auto found = nodes.find(it->first);
                if (found == nodes.end() || is_editing(it->first)) {
                    ++it;
                    continue;
                }
                found->second.set_text(copy_string(it->second.text), it->second.font_token,
                                       it->second.font_size);
                it = deferred_text.erase(it);
            }
        }
    }

    void place(NodeId id, Node& node, Node& parent, NodeId before) {
        auto& siblings = parent.children;
        const auto relative = std::find(siblings.begin(), siblings.end(), before);
        if (before != kNoNode && relative == siblings.end()) {
            throw std::invalid_argument("MountBatch sibling is in a different parent");
        }
        if (before == id) return;
        const auto old = std::find(siblings.begin(), siblings.end(), id);
        if (old != siblings.end()) siblings.erase(old);
        const auto position = std::find(siblings.begin(), siblings.end(), before);
        const auto next = siblings.insert(position, id);

        // Match LayoutPipeline paint and hit-test order: overlays above flow.
        const bool overlay = node.kind == PrimitiveKind::Overlay;
        const auto same_plane = [&](NodeId sibling) {
            return (nodes.at(sibling).kind == PrimitiveKind::Overlay) == overlay;
        };
        auto visual_before = std::find_if(next + 1, siblings.end(), same_plane);
        if (visual_before == siblings.end() && !overlay) {
            visual_before = std::find_if(siblings.begin(), siblings.end(),
                                         [&](NodeId sibling) { return !same_plane(sibling); });
        }
        [parent.child_container() addSubview:node.view
                                  positioned:visual_before == siblings.end() ? NSWindowAbove : NSWindowBelow
                                  relativeTo:visual_before == siblings.end() ? nil : nodes.at(*visual_before).view];
        node.apply_transform();
    }

    void sync_paint_order(NodeId id) {
        const auto& parent = get(id);
        auto* ranks = [NSMapTable<NSView*, NSNumber*> strongToStrongObjectsMapTable];
        const auto count = parent.children.size();
        for (size_t index = 0; index < count; ++index) {
            const auto& node = nodes.at(parent.children[index]);
            const auto fallback = index + 1 + (node.kind == PrimitiveKind::Overlay ? count : 0);
            [ranks setObject:@(node.paint_order ? node.paint_order : fallback) forKey:node.view];
        }
        [parent.child_container() sortSubviewsUsingFunction:[](NSView* a, NSView* b, void* context) {
            auto* table = (__bridge NSMapTable<NSView*, NSNumber*>*)context;
            const auto first = [table objectForKey:a].unsignedLongLongValue;
            const auto second = [table objectForKey:b].unsignedLongLongValue;
            return first < second ? NSOrderedAscending : first > second ? NSOrderedDescending : NSOrderedSame;
        } context:(__bridge void*)ranks];
    }

    void create(NodeId id, const KovaMountCreate& create, const ui::MountBatch& batch) {
        if (id == kNoNode || nodes.contains(id)) throw std::invalid_argument("duplicate MountBatch node");
        auto& parent = get(create.placement.parent);
        const auto role = static_cast<Role>(create.role);
        const auto kind = static_cast<PrimitiveKind>(create.primitive);
        const auto role_name = apple_common::accessibility_role(role);
        NSAccessibilityRole native_role = role_name.empty() ? nil : copy_string(role_name);
        NSString* label = copy_string(batch.string(create.name));
        Node node;
        node.view = make_view(kind);
        if (kind == PrimitiveKind::View || kind == PrimitiveKind::Canvas) {
            auto* view = (KovaFlippedView*)node.view;
            view->accessibilityRoot = (KovaFlippedView*)root.view;
            view->accessibilitySurface = id;
        }
        objc_setAssociatedObject(node.view, &mounted_node_id, @(id), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        if (auto* view = text_input_view(node.view)) view->hostRoot = root.view;
        node.kind = kind;
        node.role = role;
        node.accessibility = ui::mount_accessibility(batch, create);
        node.parent = create.placement.parent;
        node.view.autoresizingMask = NSViewNotSizable;
        node.view.wantsLayer = YES;
        node.set_repaint_boundary((create.boundary_flags & ui::BOUNDARY_REPAINT_LAYER) != 0);
        node.view.accessibilityElement = native_role != nil;
        node.view.accessibilityRole = native_role;
        node.view.accessibilityLabel = label;
        if (node.accessibility.heading_level) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [node.view accessibilitySetOverrideValue:@(*node.accessibility.heading_level)
                                        forAttribute:@"AXHeadingLevel"];
#pragma clang diagnostic pop
        }
        if (!node.accessibility.role_description.empty()) {
            node.view.accessibilityRoleDescription = copy_string(node.accessibility.role_description);
        }
        if (role == Role::Dialog) node.view.accessibilitySubrole = NSAccessibilityDialogSubrole;
        if (kind == PrimitiveKind::Scroll || kind == PrimitiveKind::VirtualList) {
            node.scroll = (NSScrollView*)node.view;
        }
        if (kind == PrimitiveKind::Text || kind == PrimitiveKind::Input) {
            node.field = (NSTextField*)node.view;
        }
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
        auto& siblings = get(node.parent).children;
        siblings.erase(std::find(siblings.begin(), siblings.end(), id));
        [node.view removeFromSuperview];
        for (NodeId removed : subtree) {
            if (auto* view = text_input_view(nodes.at(removed).view)) view->client.reset();
            gpu_mounts.erase(removed);
            if (auto hatch = hatch_keys.find(removed); hatch != hatch_keys.end()) {
                hatches.revoke(hatch->second);
                hatch_keys.erase(hatch);
            }
            animating.erase(removed);
            deferred_text.erase(removed);
            nodes.erase(removed);
        }
    }

    void sync_scroll_document(NodeId id) {
        const auto& node = nodes.at(id);
        NSView* document = node.child_container();
        NSSize size = node.scroll.contentSize;
        for (NodeId child : node.children) {
            const NSRect frame = nodes.at(child).view.frame;
            size.width = std::max(size.width, NSMaxX(frame));
            size.height = std::max(size.height, NSMaxY(frame));
        }
        if (!NSEqualSizes(document.frame.size, size)) [document setFrameSize:size];
        node.apply_scroll();
    }
};

MacOsNativeHost::MacOsNativeHost(MacOsHostOptions options) {
    require_main_thread();
    [NSApplication sharedApplication];
    if (options.activation_policy == MacOsActivationPolicy::Accessory) {
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    } else if (options.activation_policy == MacOsActivationPolicy::Prohibited) {
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    } else {
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    }
    state_ = std::make_unique<State>(std::move(options));
    state_->root.view = [[KovaInputRoot alloc] initWithFrame:NSZeroRect];
    state_->root.view.wantsLayer = YES;
}

MacOsNativeHost::~MacOsNativeHost() {
    assert([NSThread isMainThread]);
    state_->hatches.clear();
    state_->gpu_mounts.clear();
    state_->update_display_link(this);
    if (state_->confirmation_panel) {
        state_->confirmation_target.resolution = nil;
        [state_->confirmation_panel orderOut:nil];
        state_->confirmation_panel = nil;
    }
    if (state_->panel) {
        [state_->panel orderOut:nil];
        if (state_->root.view.superview == state_->panel.contentView) {
            [state_->root.view removeFromSuperview];
        }
        state_->panel = nil;
    }
    for (auto& [id, node] : state_->nodes) {
        if (auto* view = text_input_view(node.view)) view->client.reset();
    }
    [state_->root.view removeFromSuperview];
    for (NodeId id : state_->root.children) [state_->nodes.at(id).view removeFromSuperview];
}

const MacOsHostOptions& MacOsNativeHost::options() const noexcept {
    return state_->options;
}

void MacOsNativeHost::attach_to_view(void* parent_view) {
    require_main_thread();
    NSView* parent = (__bridge NSView*)parent_view;
    NSView* view = state_->root.view;
    if (parent == view || (parent && [parent isDescendantOf:view])) {
        throw std::invalid_argument("cannot embed an AppKit host in its own view tree");
    }
    if (parent != view.superview) {
        {
            const LayerTransaction transaction;
            [view removeFromSuperview];
            if (parent) {
                view.frame = parent.bounds;
                view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
                [parent addSubview:view];
                [parent layoutSubtreeIfNeeded];
            }
        }
        // AppKit synchronizes the new backing layer hierarchy at commit time.
        [CATransaction flush];
    }
    const LayerTransaction transaction;
    for (const auto& entry : state_->nodes) entry.second.apply_transform();
    state_->refresh_text_input_geometry();
}

static bool install_input_monitor(KovaInputRoot* root) {
    if (root->monitor) return true;
    __weak KovaInputRoot* weak = root;
    constexpr auto mask = NSEventMaskKeyDown | NSEventMaskMouseMoved | NSEventMaskMouseEntered |
        NSEventMaskMouseExited | NSEventMaskScrollWheel | NSEventMaskLeftMouseDown |
        NSEventMaskLeftMouseUp | NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDown |
        NSEventMaskRightMouseUp | NSEventMaskRightMouseDragged | NSEventMaskOtherMouseDown |
        NSEventMaskOtherMouseUp | NSEventMaskOtherMouseDragged;
    root->monitor = [NSEvent addLocalMonitorForEventsMatchingMask:mask handler:^NSEvent*(NSEvent* event) {
        auto* active = weak;
        if (!active) return event;
        try {
            NSEvent* routed = [active routeInput:event];
            if (event.window == active.window) [active refreshInputCursor];
            return routed;
        }
        catch (...) { return event; }
    }];
    root->resignObserver = [NSNotificationCenter.defaultCenter
        addObserverForName:NSWindowDidResignKeyNotification object:nil queue:nil
        usingBlock:^(NSNotification* note) {
            auto* active = weak;
            if (!active || note.object != active.window) return;
            if (const auto bound = active->inputScene.lock(); bound && bound->has_pointer_capture()) {
                try {
                    bound->pointer_event({ui::PointerKind::Cancel, static_cast<float>(active->lastPoint.x),
                                          static_cast<float>(active->lastPoint.y)});
                } catch (...) {}
            }
        }];
    return root->monitor != nil;
}

bool bind_input(MacOsNativeHost& host, std::weak_ptr<ui::SimWindow> scene) {
    require_main_thread();
    auto* root = (__bridge KovaInputRoot*)host.native_view();
    const auto previous = root->inputScene.lock();
    const auto next = scene.lock();
    if (next && !install_input_monitor(root)) return false;
    root->inputScene = std::move(scene);
    if (previous && previous != next && previous->has_pointer_capture()) {
        try {
            previous->pointer_event({ui::PointerKind::Cancel, float(root->lastPoint.x), float(root->lastPoint.y)});
        } catch (...) {}
    }
    [root refreshInputCursor];
    return true;
}

ui::Transfer host_transfer(MacOsNativeHost&, void* pasteboard) {
    require_main_thread();
    NSPasteboard* board = pasteboard ? (__bridge NSPasteboard*)pasteboard : NSPasteboard.generalPasteboard;
    return {
        .write_clipboard = [board](const ui::TransferData& data) {
            require_main_thread();
            auto* items = pasteboard_items(data);
            if (!items) return false;
            [board clearContents];
            return bool([board writeObjects:items]);
        },
        .read_clipboard = [board](ui::TransferRead complete) {
            require_main_thread();
            complete(read_pasteboard(board));
        },
    };
}

bool bind_drop_target(MacOsNativeHost& host, std::weak_ptr<ui::SimWindow> scene,
                      std::span<const std::string_view> custom_mimes) {
    require_main_thread();
    auto* root = (__bridge KovaInputRoot*)host.native_view();
    if (scene.expired()) {
        root->dropScene.reset();
        [root unregisterDraggedTypes];
        return true;
    }
    auto* types = [NSMutableArray<NSPasteboardType> arrayWithArray:@[NSPasteboardTypeString, NSPasteboardTypeHTML,
        NSPasteboardTypeTabularText, NSPasteboardTypePNG, @"public.jpeg", @"public.webp", @"org.webmproject.webp",
        transfer_type(ui::kTransferEnvelope)]];
    for (auto mime : custom_mimes) {
        if (!ui::transfer_mime_supported(mime)) return false;
        [types addObject:transfer_type(mime)];
    }
    root->dropScene = std::move(scene);
    [root registerForDraggedTypes:types];
    return true;
}

bool set_drag_data(MacOsNativeHost& host, const ui::TransferData& data) {
    require_main_thread();
    auto* root = (__bridge KovaInputRoot*)host.native_view();
    auto* items = data.empty() ? nil : pasteboard_items(data);
    if (!data.empty() && (!items || !install_input_monitor(root))) return false;
    root->pendingDrag = items;
    return true;
}

bool MacOsNativeHost::bind_text_input(NodeId id, std::shared_ptr<const ui::TextInputClient> client) {
    require_main_thread();
    const auto node = state_->nodes.find(id);
    if (node == state_->nodes.end() || (client && !client->complete())) return false;
    auto* view = text_input_view(node->second.view);
    if (!view) return false;
    const auto previous = view->client;
    if (previous == client) return true;
    if (previous && previous->cancel_composition()) [view.inputContext discardMarkedText];
    view->client = std::move(client);
    if (!view->client && view.window.firstResponder == view) [view.window makeFirstResponder:nil];
    state_->refresh_text_input_geometry();
    return true;
}

bool MacOsNativeHost::focus_text_input(NodeId id) {
    require_main_thread();
    auto* view = text_input_view((__bridge NSView*)native_view_of(id));
    return view && view->client && [view.window makeFirstResponder:view];
}

bool MacOsNativeHost::show_text_definition(NodeId id, ui::Utf16Range range) {
    require_main_thread();
    KovaTextInputView* view __attribute__((objc_precise_lifetime)) =
        text_input_view((__bridge NSView*)native_view_of(id));
    return [view showTextDefinition:range];
}

void MacOsNativeHost::set_human_editing(bool editing) noexcept {
    state_->human_editing = editing;
}

bool MacOsNativeHost::human_editing() const noexcept {
    return state_->human_editing;
}

bool MacOsNativeHost::is_human_editing() const {
    require_main_thread();
    if (state_->human_editing) return true;
    NSWindow* window = state_->human_window();
    if (!window) return false;
    NSResponder* responder = window.firstResponder;
    if (auto* view = text_input_view(responder)) return view.hasMarkedText;
    if ([responder isKindOfClass:NSTextView.class]) return YES;
    if ([responder isKindOfClass:NSTextField.class]) {
        return ((NSTextField*)responder).editable;
    }
    return active_text_editor(window) != nil;
}

bool MacOsNativeHost::has_marked_text() const {
    require_main_thread();
    auto* window = state_->human_window();
    if (auto* view = text_input_view(window.firstResponder)) return view.hasMarkedText;
    NSTextView* editor = active_text_editor(window);
    return editor != nil && editor.hasMarkedText;
}

std::optional<ui::NodeId> MacOsNativeHost::focused_editing_node() const {
    require_main_thread();
    NSWindow* window = state_->human_window();
    if (!window) return std::nullopt;
    NSResponder* responder = window.firstResponder;
    if (auto* view = text_input_view(responder); view && view->client) {
        for (const auto& [id, node] : state_->nodes) {
            if (node.view == view) return id;
        }
    }
    NSText* editor = nil;
    if ([responder isKindOfClass:NSTextView.class]) editor = (NSTextView*)responder;
    else if ([responder isKindOfClass:NSTextField.class]) {
        editor = ((NSTextField*)responder).currentEditor;
        if (!editor && ((NSTextField*)responder).editable) {
            for (const auto& [id, node] : state_->nodes) {
                if (node.field == responder) return id;
            }
        }
    }
    if (!editor) return std::nullopt;
    for (const auto& [id, node] : state_->nodes) {
        if (node.field && node.field.currentEditor == editor) return id;
    }
    return std::nullopt;
}

void MacOsNativeHost::end_human_editing() {
    state_->human_editing = false;
    flush_deferred_text();
}

void MacOsNativeHost::flush_deferred_text() {
    require_main_thread();
    state_->flush_deferred_text();
}

size_t MacOsNativeHost::deferred_text_updates() const noexcept {
    return state_->deferred_text.size();
}

void* MacOsNativeHost::create_panel() {
    require_main_thread();
    if (state_->panel) return (__bridge void*)state_->panel;
    NSView* host_parent = state_->root.view.superview;

    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                              NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable;
    if (state_->options.non_activating_panel) style |= NSWindowStyleMaskNonactivatingPanel;
    KovaPanel* panel = [[KovaPanel alloc]
        initWithContentRect:NSMakeRect(0, 0, state_->options.width, state_->options.height)
                  styleMask:style
                    backing:NSBackingStoreBuffered
                      defer:NO];
    panel.kovaNonActivating = state_->options.non_activating_panel;
    panel.title = copy_string(state_->options.title);
    panel.level = NSFloatingWindowLevel;
    panel.hidesOnDeactivate = NO;
    panel.releasedWhenClosed = NO;
    panel.becomesKeyOnlyIfNeeded = YES;
    panel.collectionBehavior |= NSWindowCollectionBehaviorCanJoinAllSpaces |
                                NSWindowCollectionBehaviorIgnoresCycle |
                                NSWindowCollectionBehaviorTransient;
    panel.contentView = [[KovaFlippedView alloc]
        initWithFrame:NSMakeRect(0, 0, state_->options.width, state_->options.height)];
    panel.initialFirstResponder = nil;
    state_->panel = panel;
    state_->panel_non_activating = state_->options.non_activating_panel;
    if (!host_parent) attach_to_view((__bridge void*)panel.contentView);
    return (__bridge void*)panel;
}

void MacOsNativeHost::destroy_panel() {
    require_main_thread();
    if (!state_->panel) return;
    [state_->panel orderOut:nil];
    if (state_->root.view.superview == state_->panel.contentView) {
        [state_->root.view removeFromSuperview];
    }
    state_->panel = nil;
}

void* MacOsNativeHost::native_panel() const {
    require_main_thread();
    return (__bridge void*)state_->panel;
}

bool MacOsNativeHost::panel_created() const noexcept {
    return state_->panel != nil;
}

bool MacOsNativeHost::panel_non_activating() const {
    require_main_thread();
    return state_->panel ? state_->panel.kovaNonActivating : state_->panel_non_activating;
}

bool MacOsNativeHost::panel_can_become_key_window() const {
    require_main_thread();
    return state_->panel && [state_->panel canBecomeKeyWindow];
}

void MacOsNativeHost::show_panel() {
    require_main_thread();
    create_panel();
    if (!state_->root.view.superview) {
        attach_to_view((__bridge void*)state_->panel.contentView);
    }
    // orderFrontRegardless displays without activating the process or asking
    // the window server for key status.
    [state_->panel orderFrontRegardless];
}

void MacOsNativeHost::hide_panel() {
    require_main_thread();
    if (state_->panel) [state_->panel orderOut:nil];
}

bool MacOsNativeHost::panel_visible() const {
    require_main_thread();
    return state_->panel && state_->panel.visible;
}

void MacOsNativeHost::present_confirmation(std::string prompt,
                                           std::function<void(bool)> resolution) {
    require_main_thread();
    @autoreleasepool {
        if (!state_->confirmation_panel) {
            constexpr CGFloat width = 440;
            constexpr CGFloat height = 168;
            NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                      NSWindowStyleMaskNonactivatingPanel;
            KovaPanel* panel = [[KovaPanel alloc]
                initWithContentRect:NSMakeRect(0, 0, width, height)
                          styleMask:style
                            backing:NSBackingStoreBuffered
                              defer:NO];
            panel.kovaNonActivating = YES;
            panel.title = @"Kova agent confirmation";
            panel.level = NSFloatingWindowLevel;
            panel.hidesOnDeactivate = NO;
            panel.releasedWhenClosed = NO;
            panel.becomesKeyOnlyIfNeeded = YES;
            panel.collectionBehavior |= NSWindowCollectionBehaviorCanJoinAllSpaces |
                                        NSWindowCollectionBehaviorIgnoresCycle |
                                        NSWindowCollectionBehaviorTransient;

            NSView* content = [[KovaFlippedView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
            NSTextField* label = [NSTextField labelWithString:@""];
            label.frame = NSMakeRect(20, 86, width - 40, 54);
            label.lineBreakMode = NSLineBreakByWordWrapping;
            label.maximumNumberOfLines = 3;
            label.accessibilityElement = YES;
            label.accessibilityRole = NSAccessibilityStaticTextRole;
            label.accessibilityLabel = @"Agent confirmation prompt";
            [content addSubview:label];

            KovaConfirmationTarget* target = [[KovaConfirmationTarget alloc] init];
            NSButton* deny = [NSButton buttonWithTitle:@"Deny" target:target action:@selector(deny:)];
            deny.frame = NSMakeRect(width - 200, 30, 80, 32);
            deny.refusesFirstResponder = YES;
            deny.keyEquivalent = @"";
            [content addSubview:deny];
            NSButton* allow = [NSButton buttonWithTitle:@"Allow" target:target action:@selector(approve:)];
            allow.frame = NSMakeRect(width - 108, 30, 88, 32);
            allow.refusesFirstResponder = YES;
            allow.keyEquivalent = @"";
            [content addSubview:allow];

            panel.contentView = content;
            panel.initialFirstResponder = nil;
            state_->confirmation_panel = panel;
            state_->confirmation_target = target;
        }

        std::function<void(bool)> superseded;
        if (state_->confirmation_target.resolution) {
            superseded = std::move(state_->confirmation_resolution);
            state_->confirmation_resolution = {};
            state_->confirmation_target.resolution = nil;
        }
        state_->confirmation_text = std::move(prompt);
        NSTextField* label = (NSTextField*)state_->confirmation_panel.contentView.subviews.firstObject;
        label.stringValue = copy_string(state_->confirmation_text);
        state_->confirmation_resolution = std::move(resolution);
        __weak KovaPanel* panel = state_->confirmation_panel;
        KovaConfirmationTarget* target = state_->confirmation_target;
        target.resolution = ^(BOOL approved) {
            auto completion = std::move(state_->confirmation_resolution);
            state_->confirmation_resolution = {};
            state_->confirmation_text.clear();
            [panel orderOut:nil];
            if (completion) completion(approved == YES);
        };
        [state_->confirmation_panel orderFrontRegardless];
        if (superseded) superseded(false);
    }
}

void MacOsNativeHost::resolve_confirmation(bool approved) {
    require_main_thread();
    if (!state_->confirmation_target) return;
    if (approved) [state_->confirmation_target approve:nil];
    else [state_->confirmation_target deny:nil];
}

void MacOsNativeHost::dismiss_confirmation() {
    resolve_confirmation(false);
}

bool MacOsNativeHost::confirmation_visible() const {
    require_main_thread();
    return state_->confirmation_panel && state_->confirmation_panel.visible;
}

std::string MacOsNativeHost::confirmation_prompt() const {
    require_main_thread();
    return state_->confirmation_text;
}

void* MacOsNativeHost::native_confirmation_panel() const {
    require_main_thread();
    return (__bridge void*)state_->confirmation_panel;
}

bool MacOsNativeHost::confirmation_can_become_key_window() const {
    require_main_thread();
    return state_->confirmation_panel && [state_->confirmation_panel canBecomeKeyWindow];
}

void MacOsNativeHost::apply(ui::MountBatch batch) {
    require_main_thread();
    state_->flush_deferred_text();
    @autoreleasepool {
        const LayerTransaction transaction;
        std::unordered_set<NodeId> resized_scrolls, reordered;
        const auto note_scroll = [&](NodeId id) {
            if (state_->get(id).scroll) resized_scrolls.insert(id);
        };
        using enum ui::MountOpcode;
        for (uint32_t i = 0; i < batch.size(); ++i) {
            const auto op = batch.op(i);
            const auto opcode = static_cast<ui::MountOpcode>(op.opcode);
            const auto id = op.node_id;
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
                state_->update_display_link(this);
                break;
            case MoveNode:
                if (node.parent != op.payload.move.parent) {
                    throw std::invalid_argument("MountBatch move must stay in the same parent");
                }
                state_->place(id, node, state_->get(node.parent), op.payload.move.before);
                if (node.paint_order) reordered.insert(node.parent);
                break;
            case SetComposite:
                if (node.set_target(op.payload.composite)) state_->animating.insert(id);
                else state_->animating.erase(id);
                break;
            case SetPaint:
                node.set_paint(op.payload.paint);
                break;
            case SetBounds:
                if (node.paint_order != op.payload.bounds.paint_order) {
                    node.paint_order = op.payload.bounds.paint_order;
                    reordered.insert(node.parent);
                }
                node.set_bounds(op.payload.bounds);
                note_scroll(id);
                note_scroll(node.parent);
                break;
            case SetText: {
                const auto text = copy_string(batch.string(op.payload.text.text));
                if (state_->is_editing(id)) {
                    const auto font_token = op.payload.text.font_token |
                        (op.payload.text.tabular_nums ? apple_common::tabular_nums : 0);
                    state_->deferred_text[id] = {
                        utf8(text), font_token, op.payload.text.font_size};
                } else {
                    node.set_text(text, op.payload.text, batch.prepared_text(op.payload.text));
                }
                break;
            }
            case SetRepaintLayer:
                node.set_repaint_boundary(op.payload.repaint_layer != 0);
                break;
            case SetName:
                node.view.accessibilityLabel = copy_string(batch.string(op.payload.name));
                break;
            case SetTextSpans:
                node.set_text_spans(batch.text_spans(op.payload.text_spans));
                break;
            default:
                throw std::invalid_argument("unknown MountBatch opcode");
            }
        }
        for (uint32_t i = 0; i < batch.size(); ++i) {
            const auto op = batch.op(i);
            if (op.opcode != KOVA_MOUNT_SET_TEXT && op.opcode != KOVA_MOUNT_SET_BOUNDS) continue;
            if (const auto found = state_->nodes.find(op.node_id); found != state_->nodes.end())
                found->second.sync_legacy_text();
        }
        for (NodeId id : reordered) {
            if (id == kNoNode || state_->nodes.contains(id)) state_->sync_paint_order(id);
        }
        for (NodeId id : resized_scrolls) {
            if (state_->nodes.contains(id)) state_->sync_scroll_document(id);
        }
    }
    state_->refresh_text_input_geometry();
    auto* root = (KovaInputRoot*)state_->root.view;
    if (batch.virtual_accessibility()) root->accessibilityScene = batch.virtual_accessibility();
    [root refreshInputCursor];
}

void MacOsNativeHost::set_spring(NodeId id, std::optional<Spring> spring) {
    require_main_thread();
    auto& node = state_->nodes.at(id);
    if (spring && (!std::isfinite(spring->angular_frequency) || spring->angular_frequency <= 0)) {
        throw std::invalid_argument("invalid UI spring frequency");
    }
    node.spring.set_frequency(spring ? spring->angular_frequency : 0);
    if (!spring && state_->animating.erase(id)) {
        const LayerTransaction transaction;
        node.apply_transform();
    }
}

bool MacOsNativeHost::step_animations(double dt_sec) {
    require_main_thread();
    apple_common::CompositeSpring::validate_timestep(dt_sec);
    if (dt_sec == 0 || state_->animating.empty()) return !state_->animating.empty();
    const LayerTransaction transaction;
    for (auto it = state_->animating.begin(); it != state_->animating.end();) {
        auto& node = state_->nodes.at(*it);
        if (!node.spring.step(dt_sec)) {
            it = state_->animating.erase(it);
        } else {
            ++it;
        }
        node.apply_transform();
    }
    state_->refresh_text_input_geometry();
    return !state_->animating.empty();
}

std::shared_ptr<const ui::GpuSurface> macos_gpu_surface(IOSurfaceRef surface) {
    return surface ? std::make_shared<MacGpuSurface>(surface) : nullptr;
}

NSView* appkit_view(ui::HatchView<ui::AppKitView> view) noexcept {
    return (__bridge NSView*)reinterpret_cast<void*>(view.raw());
}

ui::Hatch<ui::AppKitView> MacOsNativeHost::hatch(NodeId id) {
    require_main_thread();
    const auto& node = state_->get(id);
    auto& key = state_->hatch_keys[id];
    if (!key.key()) key = state_->hatches.publish<ui::AppKitView>(
        reinterpret_cast<uintptr_t>((__bridge void*)node.view));
    return key;
}

void MacOsNativeHost::set_gpu_view(NodeId id, std::shared_ptr<ui::GpuViewHost> host) {
    require_main_thread();
    auto& node = state_->get(id);
    const auto existing = state_->gpu_mounts.find(id);
    if (existing != state_->gpu_mounts.end() && existing->second->host == host) return;
    if (host && std::ranges::any_of(state_->gpu_mounts, [&](const auto& entry) {
        return entry.second->host == host;
    })) throw std::invalid_argument("GpuViewHost is already mounted");
    state_->gpu_mounts.erase(id);
    if (host) {
        const LayerTransaction transaction;
        auto mount = std::make_unique<GpuMount>();
        mount->host = std::move(host);
        mount->view = [[KovaGpuSurfaceView alloc] initWithFrame:node.view.bounds];
        mount->view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        CALayer* layer = [CALayer layer];
        layer.masksToBounds = YES;
        layer.cornerRadius = node.view.layer.cornerRadius;
        mount->view.layer = layer;
        mount->view.wantsLayer = YES;
        [node.view addSubview:mount->view positioned:node.backdrop ? NSWindowAbove : NSWindowBelow
                   relativeTo:node.backdrop];
        mount->present();
        state_->gpu_mounts.emplace(id, std::move(mount));
    }
    state_->update_display_link(this);
}

size_t MacOsNativeHost::present_gpu_frames() {
    require_main_thread();
    if (state_->gpu_mounts.empty()) return 0;
    const LayerTransaction transaction;
    size_t presented = 0;
    for (auto& [id, mount] : state_->gpu_mounts) {
        mount->view.layer.cornerRadius = state_->get(id).view.layer.cornerRadius;
        presented += mount->present();
    }
    return presented;
}

void* MacOsNativeHost::native_view() const {
    require_main_thread();
    return (__bridge void*)state_->root.view;
}

void* MacOsNativeHost::native_view_of(NodeId id) const {
    require_main_thread();
    return (__bridge void*)state_->nodes.at(id).view;
}

size_t MacOsNativeHost::node_count() const {
    require_main_thread();
    return state_->nodes.size();
}

ui::Rect MacOsNativeHost::bounds_of(NodeId id) const {
    NSView* view = (__bridge NSView*)native_view_of(id);
    const auto r = view.frame;
    return {static_cast<float>(r.origin.x), static_cast<float>(r.origin.y),
            static_cast<float>(r.size.width), static_cast<float>(r.size.height)};
}

std::string MacOsNativeHost::text_of(NodeId id) const {
    require_main_thread();
    const auto& node = state_->nodes.at(id);
    return utf8(node.field ? node.field.stringValue : node.text);
}

bool MacOsNativeHost::layer_backed(NodeId id) const {
    NSView* view = (__bridge NSView*)native_view_of(id);
    return view.layer != nil;
}

std::string MacOsNativeHost::accessibility_role_of(NodeId id) const {
    NSView* view = (__bridge NSView*)native_view_of(id);
    return view.isAccessibilityElement ? utf8(view.accessibilityRole) : std::string{};
}

bool MacOsNativeHost::has_visual_effect_backdrop(NodeId id) const {
    require_main_thread();
    const auto& node = state_->nodes.at(id);
    return node.backdrop && node.backdrop.superview == node.view;
}

std::string MacOsNativeHost::accessibility_tree_json() const {
    require_main_thread();
    const auto scene = ((KovaInputRoot*)state_->root.view)->accessibilityScene;
    if (scene) scene->set_active(true);
    return apple_common::accessibility_tree_json(state_->root.children, [&](NodeId id) {
        const auto& node = state_->nodes.at(id);
        const auto frame = node.view.frame;
        return apple_common::AccessibilityNode{
            node.view.isAccessibilityElement ? utf8(node.view.accessibilityRole) : std::string{},
            utf8(node.view.accessibilityLabel),
            {frame.origin.x, frame.origin.y, frame.size.width, frame.size.height},
            node.children,
            node.accessibility,
            scene ? scene->project(id) : std::vector<ui::ProjectedAccessNode>{},
        };
    });
}

ui::ShapedText MacOsNativeHost::measure_text(std::string_view text, uint32_t font_token,
                                             float font_size, float width) {
    const bool tabular_nums = (font_token & apple_common::tabular_nums) != 0 ||
        (font_token & ~apple_common::tabular_nums) ==
            static_cast<uint32_t>(ui::FontToken::TabularNums);
    return ui::prepare_native_text(
        text, font_token & ~apple_common::tabular_nums, font_size, width,
        tabular_nums ? ui::FontVariantNumeric::TabularNums : ui::FontVariantNumeric::Normal)->bounds;
}

namespace {

struct AppKitAgentPlatform {
    using Host = MacOsNativeHost;
    using Options = MacOsAgentOptions;
    using Handle = MacOsAgentHandle;
    using Mount = MacOsAgentMount;
    using State = MacOsAgentState;
    using Invocation = MacOsAgentInvocation;
    using Decision = MacOsAgentDecision;
    using Dispatch = MacOsAgentDispatch;

    static bool present_prompt(const Options& options) {
        return options.present_non_activating_prompt;
    }
};

} // namespace

struct MacOsAgentBridge::Impl : apple_common::AgentBridge<AppKitAgentPlatform> {};

MacOsAgentBridge::MacOsAgentBridge(MacOsNativeHost* host, MacOsAgentOptions options)
    : impl_(std::make_unique<Impl>()) {
    impl_->host = host;
    impl_->options = std::move(options);
}

MacOsAgentBridge::~MacOsAgentBridge() = default;

MacOsAgentHandle MacOsAgentBridge::mount(MacOsAgentMount binding) {
    return impl_->mount(std::move(binding));
}

bool MacOsAgentBridge::unmount(MacOsAgentHandle handle) {
    return impl_->unmount(handle);
}

bool MacOsAgentBridge::is_live(MacOsAgentHandle handle) const noexcept {
    return impl_->is_live(handle);
}

void MacOsAgentBridge::set_host(MacOsNativeHost* host) noexcept {
    impl_->host = host;
}

void MacOsAgentBridge::set_options(MacOsAgentOptions options) {
    impl_->options = std::move(options);
}

std::string MacOsAgentBridge::accessibility_tree_json() const {
    return impl_->host ? impl_->host->accessibility_tree_json() : "null";
}

std::string MacOsAgentBridge::snapshot() {
    return impl_->snapshot();
}

std::string MacOsAgentBridge::query(std::string_view request) {
    return impl_->query(request);
}

std::string MacOsAgentBridge::act(std::string_view request) {
    return impl_->act(request);
}

} // namespace kova::ui_host
