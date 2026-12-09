#include "kova/ui_host/apple_common.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/ui_host/macos_host.hpp"
#include "kova/common/json.hpp"

#import <Cocoa/Cocoa.h>
#import <CoreText/CoreText.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <source_location>
#include <sstream>
#include <thread>
#include <variant>

namespace {

using namespace kova::ui;
using kova::ui_host::MacOsNativeHost;
using namespace kova::ui_host;
using namespace kova::view_backend;
using kova::common::Json;
using kova::common::JsonReader;
using enum MountOpcode;
using enum PrimitiveKind;

void check(bool condition, std::string_view message = "check failed",
           std::source_location at = std::source_location::current()) {
    if (condition) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << message << '\n';
    std::exit(EXIT_FAILURE);
}

size_t count_ops(MountBatch batch, MountOpcode opcode) {
    size_t count = 0;
    for (uint32_t i = 0; i < batch.size(); ++i) {
        count += batch.op(i).opcode == static_cast<uint8_t>(opcode);
    }
    return count;
}

struct JsonReply {
    explicit JsonReply(std::string message)
        : wire(std::move(message)), json(JsonReader(wire).read()) {}
    JsonReply(const JsonReply&) = delete;
    JsonReply& operator=(const JsonReply&) = delete;

    const Json::Array& items() const { return json.items(); }
    const Json& at(std::string_view key) const { return json.at(key); }
    std::string code() const {
        return json.at("failed_step").at("code").text();
    }
    const Json* entry(std::string_view label) const {
        for (const auto& entry : json.items()) {
            if (entry.at("label").text() == label) return &entry;
        }
        return nullptr;
    }

    std::string wire;
    Json json;
};

bool json_equal(const Json& left, const Json& right) {
    if (left.value.index() != right.value.index()) return false;
    if (const auto* value = std::get_if<bool>(&left.value)) {
        return *value == std::get<bool>(right.value);
    }
    if (const auto* value = std::get_if<Json::Number>(&left.value)) {
        return value->text == std::get<Json::Number>(right.value).text;
    }
    if (const auto* value = std::get_if<std::string>(&left.value)) {
        return *value == std::get<std::string>(right.value);
    }
    if (const auto* value = std::get_if<Json::Array>(&left.value)) {
        const auto& other = std::get<Json::Array>(right.value);
        if (value->size() != other.size()) return false;
        for (size_t i = 0; i < value->size(); ++i) {
            if (!json_equal((*value)[i], other[i])) return false;
        }
        return true;
    }
    if (const auto* value = std::get_if<Json::Object>(&left.value)) {
        const auto& other = std::get<Json::Object>(right.value);
        if (value->size() != other.size()) return false;
        for (const auto& [key, member] : *value) {
            const auto found = other.find(key);
            if (found == other.end() || !json_equal(member, found->second)) return false;
        }
        return true;
    }
    return true;
}

std::string read_text(std::string_view relative) {
    const auto path = std::filesystem::path(KOVA_UI_SOURCE_DIR) / relative;
    std::ifstream input(path);
    if (!input) throw std::runtime_error("cannot open fixture " + path.string());
    std::ostringstream contents;
    contents << input.rdbuf();
    return contents.str();
}

AgentPolicy parse_policy(std::string_view name) {
    if (name == "Allow") return AgentPolicy::Allow;
    if (name == "Confirm") return AgentPolicy::Confirm;
    if (name == "Secret") return AgentPolicy::Secret;
    if (name == "Hidden") return AgentPolicy::Hidden;
    if (name == "Redact") return AgentPolicy::Redact;
    if (name == "Deny") return AgentPolicy::Deny;
    throw std::runtime_error("unknown fixture policy");
}

AgentNodeDescriptor parse_descriptor(const Json& json,
                                     std::optional<AgentPolicy>& output_mask) {
    AgentNodeDescriptor descriptor;
    descriptor.template_id = *json.at("template_id").number<uint32_t>();
    descriptor.structural_slot_id = *json.at("structural_slot_id").number<uint32_t>();
    descriptor.component_kind = json.at("component_kind").text();
    descriptor.label = json.at("label").text();
    for (const auto& section : json.at("section_chain").items()) {
        descriptor.section_chain.push_back(section.text());
    }
    descriptor.policy_kind = parse_policy(json.at("policy_kind").text());
    descriptor.agent_flags = *json.at("agent_flags").number<uint8_t>();
    if (json.at("confirmation_prompt").source.size()) {
        descriptor.confirmation_prompt = json.at("confirmation_prompt").text();
    }
    if (json.at("output_mask").source.size()) {
        output_mask = parse_policy(json.at("output_mask").text());
    }
    const auto& domain = json.at("value_domain");
    const auto kind = domain.at("kind").text();
    if (kind == "Bool") descriptor.value_domain.kind = AgentDomainKind::Bool;
    else if (kind == "Text") descriptor.value_domain.kind = AgentDomainKind::Text;
    else if (kind == "Number") descriptor.value_domain.kind = AgentDomainKind::Number;
    else if (kind == "ClosedItems") descriptor.value_domain.kind = AgentDomainKind::ClosedItems;
    if (descriptor.value_domain.kind == AgentDomainKind::ClosedItems) {
        for (const auto& item : domain.at("items").items()) {
            AgentItem parsed;
            parsed.label = item.at("label").text();
            const auto& value = item.at("value");
            if (const auto* text = std::get_if<std::string>(&value.value)) {
                parsed.value = *text;
            } else if (const auto* flag = std::get_if<bool>(&value.value)) {
                parsed.value = *flag;
            } else {
                parsed.value = *value.number<int64_t>();
            }
            descriptor.value_domain.items.push_back(std::move(parsed));
        }
    }
    for (const auto& action : json.at("actions").items()) {
        AgentAction parsed;
        parsed.name = action.at("name").text();
        parsed.callback_import = *action.at("callback_import").number<uint32_t>();
        for (const auto& codec : action.at("args").items()) {
            parsed.args.push_back(static_cast<CodecId>(*codec.number<uint16_t>()));
        }
        descriptor.actions.push_back(std::move(parsed));
    }
    return descriptor;
}

std::string descriptor_key(const AgentNodeDescriptor& descriptor) {
    std::string key;
    for (const auto& section : descriptor.section_chain) {
        key += section;
        key += '\x1f';
    }
    key += descriptor.label;
    return key;
}

std::string entry_key(const Json& entry) {
    std::string key;
    for (const auto& section : entry.at("section_chain").items()) {
        key += section.text();
        key += '\x1f';
    }
    key += entry.at("label").text();
    return key;
}

Literal text_value(std::string text) {
    return Literal{CodecId::GermanString24, 0, std::move(text)};
}

NSView* native(const MacOsNativeHost& host, NodeId id) {
    return (__bridge NSView*)host.native_view_of(id);
}

NodeId add(SimWindow& sim, NodeId parent, PrimitiveKind kind, Role role,
           std::string name, float width, float height, std::string text = {}) {
    NodeSpec spec;
    spec.primitive = kind;
    spec.role = role;
    spec.name = std::move(name);
    spec.text = std::move(text);
    spec.style.width = width;
    spec.style.height = height;
    return sim.create_node(parent, std::move(spec));
}

struct Workspace {
    SimWindow sim{{420, 360}, nullptr, kova::ui::TextBackend::Native};
    MacOsNativeHost host;
    NodeId root = add(sim, kNoNode, View, Role::Group, "Workspace", -1, -1);
    NodeId header = add(sim, root, View, Role::Group, "Header", 370, 35);
    NodeId title = add(sim, header, Text, Role::Heading, "Heading", 160, 26, "Kova 日本語");
    NodeId button = add(sim, header, View, Role::Button, "Refresh", 80, 26);
    NodeId button_text = add(sim, button, Text, Role::Text, "Refresh label", 80, 26, "Refresh");
    NodeId image = add(sim, root, Image, Role::Image, "Preview", 76, 34);
    NodeId scroll = add(sim, root, Scroll, Role::Group, "Inspector", 220, 48);
    NodeId input = add(sim, scroll, Input, Role::TextBox, "Search", 180, 30, "調べる");
    NodeId link = add(sim, scroll, Text, Role::Link, "Help", 180, 50, "Help");
    NodeId list = add(sim, root, VirtualList, Role::List, "Recent files", 270, 72);
    NodeId first = add(sim, list, View, Role::ListItem, "Report 101", 254, 32);
    NodeId second = add(sim, list, View, Role::Option, "Report 202", 254, 32);
    NodeId third = add(sim, list, View, Role::ListItem, "Report 303", 254, 32);
    NodeId file_name = add(sim, second, Text, Role::Text, "Name", 200, 26, "Quarterly report");
    NodeId canvas = add(sim, root, Canvas, Role::None, "Plot", 140, 50);
    NodeId status = add(sim, root, Text, Role::Status, "Connection", 140, 24, "Connected");
    NodeId overlay = add(sim, root, Overlay, Role::Dialog, "Details", 130, 38);

    Workspace() {
        auto style = sim.layout().node(root).style;
        style.padding = Edges::all(10);
        style.gap = 5;
        sim.set_style(root, style);

        style = sim.layout().node(header).style;
        style.direction = Direction::Row;
        style.gap = 4;
        style.paint.backdrop = 1; // MacBackdrop.HeaderView
        sim.set_style(header, style);

        style = sim.layout().node(canvas).style;
        style.repaint_boundary = true;
        sim.set_style(canvas, style);

        style = sim.layout().node(overlay).style;
        style.overlay_x = 250;
        style.overlay_y = 90;
        sim.set_style(overlay, style);

        // A later in-flow child still belongs below the overlay.
        add(sim, root, View, Role::None, "", 90, 10);
        host.apply(sim.commit());
    }
};

NSString* expected_role(Role role) {
    NSString* roles[] = {
        @"", NSAccessibilityGroupRole, @"AXHeading", NSAccessibilityStaticTextRole,
        NSAccessibilityButtonRole, NSAccessibilityLinkRole, NSAccessibilityImageRole,
        NSAccessibilityListRole, NSAccessibilityRowRole, NSAccessibilityRowRole,
        NSAccessibilityTextFieldRole, NSAccessibilityGroupRole, NSAccessibilityStaticTextRole,
    };
    return roles[static_cast<size_t>(role)];
}

size_t check_subtree(const Workspace& ws, NodeId id, NSView* parent) {
    const auto& retained = ws.sim.layout().node(id);
    NSView* view = native(ws.host, id);
    const auto bounds = retained.bounds;
    check(view.superview == parent && parent.isFlipped, retained.name);
    check(ws.host.bounds_of(id) == bounds, retained.name);
    check(NSEqualRects(view.frame, NSMakeRect(bounds.x, bounds.y, bounds.w, bounds.h)), retained.name);
    check(ws.host.accessibility_role_of(id) == expected_role(retained.role).UTF8String, retained.name);
    check(view.isAccessibilityElement == (retained.role != Role::None), retained.name);
    NSString* name = [[NSString alloc] initWithBytes:retained.name.data()
                                              length:retained.name.size()
                                            encoding:NSUTF8StringEncoding];
    check([view.accessibilityLabel isEqualToString:name], retained.name);
    if (retained.role == Role::Dialog) {
        check([view.accessibilitySubrole isEqualToString:NSAccessibilityDialogSubrole]);
    }

    NSView* content = view;
    if (retained.primitive == Scroll || retained.primitive == VirtualList) {
        check([view isKindOfClass:NSScrollView.class]);
        content = ((NSScrollView*)view).documentView;
    }
    NSMutableArray<NSView*>* expected = [NSMutableArray array];
    NSMutableArray<NSView*>* overlays = [NSMutableArray array];
    if (ws.host.has_visual_effect_backdrop(id)) {
        check([content.subviews.firstObject isKindOfClass:NSVisualEffectView.class]);
        [expected addObject:content.subviews.firstObject];
    }
    size_t count = 1;
    for (auto child = retained.first_child; child != kNoNode;
         child = ws.sim.layout().node(child).next_sibling) {
        const bool overlay = ws.sim.layout().node(child).primitive == Overlay;
        [(overlay ? overlays : expected) addObject:native(ws.host, child)];
        count += check_subtree(ws, child, content);
    }
    [expected addObjectsFromArray:overlays];
    // Controls such as NSImageView can also host private AppKit subviews.
    NSMutableArray<NSView*>* mounted = [NSMutableArray array];
    for (NSView* child in content.subviews) {
        if ([expected containsObject:child]) [mounted addObject:child];
    }
    check([mounted isEqualToArray:expected], "native subview order follows layout paint order");
    return count;
}

void check_parity(const Workspace& ws) {
    @autoreleasepool {
        NSView* container = (__bridge NSView*)ws.host.native_view();
        check(container.subviews.count == 1);
        const auto checked = check_subtree(ws, ws.root, container);
        check(checked == ws.host.node_count(), "every retained node has one native view");
    }
}

void settled_layout(const MacOsNativeHost& host) {
    @autoreleasepool {
        NSView* view = (__bridge NSView*)host.native_view();
        [view updateConstraintsForSubtreeIfNeeded];
        [view layoutSubtreeIfNeeded];
        [CATransaction flush];
    }
}

struct LayoutFlag {
    void* view;
    bool layout;
    bool constraints;
    bool operator==(const LayoutFlag&) const = default;
};

using LayoutFlags = std::vector<LayoutFlag>;

void collect_layout_flags(NSView* view, LayoutFlags& flags) {
    flags.push_back({(__bridge void*)view, view.needsLayout, view.needsUpdateConstraints});
    for (NSView* child in view.subviews) collect_layout_flags(child, flags);
}

LayoutFlags layout_flags(NSView* view) {
    // AppKit can leave private detached control subviews pending constraints.
    LayoutFlags flags;
    @autoreleasepool {
        collect_layout_flags(view, flags);
    }
    return flags;
}

NSWindow* make_human_window(NSRect frame, NSView* content) {
    NSWindow* window = [[NSWindow alloc] initWithContentRect:frame
                                                   styleMask:NSWindowStyleMaskTitled
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    window.contentView = content;
    window.releasedWhenClosed = NO;
    [window makeKeyWindow];
    return window;
}

void check_composite(CALayer* layer, const Composite& c) {
    const auto expected = CGAffineTransformMake(c.a, c.b, c.c, c.d, c.tx, c.ty);
    check(CATransform3DEqualToTransform(layer.transform, CATransform3DMakeAffineTransform(expected)));
    check(layer.opacity == c.opacity);
    check(layer.animationKeys.count == 0, "implicit Core Animation actions are disabled");
}

void check_rgba(CGColorRef color, const std::array<int, 4>& expected) {
    check(color != nullptr && CGColorGetNumberOfComponents(color) == expected.size());
    const CGFloat* components = CGColorGetComponents(color);
    for (size_t i = 0; i < expected.size(); ++i) {
        check(std::abs(components[i] - expected[i] / 255.0) < 0.000001);
    }
}

void test_custom_text_input() {
    MacOsNativeHost host;
    auto sim = std::make_shared<SimWindow>(Viewport{240, 160});
    const auto root = sim->create_node(kNoNode, {.primitive = View});
    const auto canvas = sim->create_node(root, {.primitive = Canvas, .style = {.height = 160}});
    const auto content = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 340, 260)];
    const auto container = [[NSView alloc] initWithFrame:NSMakeRect(29, 41, 240, 160)];
    [content addSubview:container];
    const auto window = make_human_window(NSMakeRect(80, 90, 340, 260), content);
    host.attach_to_view((__bridge void*)container);
    host.apply(sim->commit());

    std::optional<kova::ui::Utf16Range> mark;
    std::optional<kova::ui::Utf16Range> replacement;
    kova::ui::Utf16Range selected{};
    std::u16string text;
    float caret_y = 30;
    unsigned commands = 0;
    bool detach_on_text_query = false;
    std::weak_ptr<const TextInputClient> bound_surface;
    auto surface = std::make_shared<TextInputClient>(TextInputClient{
        .replace_text = [&](auto range, auto value) { replacement = range; text = value; mark.reset(); },
        .set_marked_text = [&](auto range, auto value, kova::ui::Utf16Range local) {
            replacement = range;
            text = value;
            selected = {local.start + 2, local.end + 2};
            if (value.empty()) mark.reset();
            else mark = kova::ui::Utf16Range{2, 2 + static_cast<uint32_t>(value.size())};
        },
        .unmark_text = [&] { mark.reset(); },
        .insert_newline = [&] { commands |= 1; },
        .delete_backward = [&] { commands |= 2; },
        .delete_forward = [&] { commands |= 4; },
        .selection = [&] { return TextSelection{selected.end, selected.start}; },
        .marked_range = [&] { return mark; },
        .text_for_range = [&](kova::ui::Utf16Range range) {
            if (detach_on_text_query) {
                check(host.bind_text_input(canvas, nullptr));
                check(!bound_surface.expired(), "the lookup retains its client during the callback");
            }
            return text.substr(range.start - 2, range.end - range.start);
        },
        .bounds_for_range = [&](kova::ui::Utf16Range range) -> std::optional<kova::ui::Rect> {
            if (range.start < 2) return {};
            return kova::ui::Rect{15, caret_y, 4, 12};
        },
        .character_index_at = [&](TextPoint point) -> std::optional<uint32_t> {
            return std::abs(point.x - 15) < 0.01 && std::abs(point.y - caret_y) < 0.01
                ? std::optional<uint32_t>{2} : std::nullopt;
        },
    });
    check(host.bind_text_input(canvas, surface) && host.focus_text_input(canvas));
    id<NSTextInputClient> input = (id<NSTextInputClient>)native(host, canvas);
    check(window.firstResponder == native(host, canvas) && host.focused_editing_node() == canvas);

    [window orderFront:nil];
    [window makeKeyWindow];
    check(bind_input(host, sim));
    unsigned key_events = 0;
    bool consume_enter = true;
    sim->on_input_event(canvas, [&](SimWindow&, NodeId id, const InputEvent& event) {
        const auto& key = std::get<KeyEvent>(event);
        check(id == canvas && key.key == Key::Enter && key.code == PhysicalKey::Enter && key.timestamp_ms == 18000);
        ++key_events;
        return consume_enter;
    });
    const auto enter = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:0
        timestamp:18 windowNumber:window.windowNumber context:nil characters:@"\r"
        charactersIgnoringModifiers:@"\r" isARepeat:NO keyCode:36];
    [NSApp sendEvent:enter];
    check(key_events == 1 && commands == 0, "consumed key should bypass AppKit text commands");
    consume_enter = false;
    [NSApp sendEvent:enter];
    check(key_events == 2 && commands == 1, "unconsumed key should reach AppKit text commands");
    check(bind_input(host, {}));
    commands = 0;

    [input setMarkedText:@"nihao" selectedRange:NSMakeRange(2, 3) replacementRange:NSMakeRange(2, 0)];
    check(text == u"nihao" && replacement == kova::ui::Utf16Range{2, 2} && host.is_human_editing());
    [input setMarkedText:[[NSAttributedString alloc] initWithString:@"你𠮷"]
           selectedRange:NSMakeRange(1, 2) replacementRange:NSMakeRange(NSNotFound, 0)];
    check(host.has_marked_text() && NSEqualRanges(input.markedRange, NSMakeRange(2, 3)));
    check(NSEqualRanges(input.selectedRange, NSMakeRange(3, 2)) && !replacement);
    NSRange actual;
    check([[input attributedSubstringForProposedRange:NSMakeRange(2, 3) actualRange:&actual].string
        isEqualToString:@"你𠮷"]);
    check(NSEqualRanges(actual, NSMakeRange(2, 3)));
    for (float y : {30.0f, 45.0f}) {
        caret_y = y;
        const auto rect = [input firstRectForCharacterRange:NSMakeRange(2, 0) actualRange:&actual];
        const auto expected = [window convertRectToScreen:
            [container convertRect:NSMakeRect(15, NSHeight(container.bounds) - y - 12, 4, 12) toView:nil]];
        check(NSEqualRects(rect, expected) && NSEqualRanges(actual, NSMakeRange(2, 0)));
        check([input characterIndexForPoint:NSMakePoint(NSMinX(rect), NSMaxY(rect))] == 2);
    }
    // Capture the AppKit call without opening a system dictionary window.
    const auto definition = class_getInstanceMethod(NSView.class,
        @selector(showDefinitionForAttributedString:atPoint:));
    __block NSPoint definition_point = NSZeroPoint;
    __block NSString* definition_text = nil;
    const auto capture = imp_implementationWithBlock(^(NSView*, NSAttributedString* value, NSPoint point) {
        definition_text = value.string;
        definition_point = point;
    });
    const auto original = method_setImplementation(definition, capture);
    const auto shown = host.show_text_definition(canvas, {2, 5});
    method_setImplementation(definition, original);
    imp_removeBlock(capture);
    check(shown && [definition_text isEqualToString:@"你𠮷"]);
    const auto baseline = NSMakePoint(15, NSHeight(container.bounds) - caret_y - 12);
    check(NSEqualPoints(definition_point, [native(host, canvas) convertPoint:baseline fromView:container]));

    [input doCommandBySelector:@selector(cancelOperation:)];
    check(text.empty() && !host.has_marked_text() && !host.is_human_editing());
    [input setMarkedText:@"你好" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
    [input insertText:@"您好" replacementRange:NSMakeRange(2, 2)];
    check(text == u"您好" && replacement == kova::ui::Utf16Range{2, 4} && !host.has_marked_text());
    [input doCommandBySelector:@selector(insertNewline:)];
    [input doCommandBySelector:@selector(deleteBackward:)];
    [input doCommandBySelector:@selector(deleteForward:)];
    check(commands == 7);
    bound_surface = surface;
    surface.reset();
    detach_on_text_query = true;
    check(!host.show_text_definition(canvas, {2, 4}));
    check(bound_surface.expired() && window.firstResponder != native(host, canvas));
    [window close];
}

void test_input_rebinding() {
    MacOsNativeHost host({.width = 100, .height = 80});
    auto scene = std::make_shared<SimWindow>(Viewport{100, 80});
    const auto node = scene->create_node(kNoNode, {});
    (void)scene->commit();
    unsigned cancels = 0;
    scene->on_input_event(node, [&](SimWindow&, NodeId, const InputEvent& event) {
        if (const auto* pointer = std::get_if<PointerEvent>(&event); pointer && pointer->kind == PointerKind::Cancel)
            ++cancels;
        return false;
    });
    const auto down = PointerEvent{PointerKind::Down, 10, 10, PointerButton::Primary};
    check(bind_input(host, scene));
    scene->pointer_event(down);
    check(scene->has_pointer_capture());
    check(bind_input(host, scene) && scene->has_pointer_capture());
    auto replacement = std::make_shared<SimWindow>(Viewport{100, 80});
    check(bind_input(host, replacement));
    check(!scene->has_pointer_capture() && cancels == 1);
    check(bind_input(host, scene));
    scene->pointer_event(down);
    check(scene->has_pointer_capture());
    check(bind_input(host, {}));
    check(!scene->has_pointer_capture() && cancels == 2);

    bool dragging = false;
    scene->on_input_event(node, [&](SimWindow&, NodeId, const InputEvent& event) {
        const auto* pointer = std::get_if<PointerEvent>(&event);
        if (!pointer) return false;
        if (pointer->kind == PointerKind::Down) {
            check(bind_input(host, replacement));
            check(!scene->has_pointer_capture() && cancels == 2);
            dragging = true;
        } else if (pointer->kind == PointerKind::Cancel) {
            check(dragging);
            dragging = false;
            ++cancels;
        }
        return false;
    });
    check(bind_input(host, scene));
    scene->pointer_event(down);
    check(!dragging && !scene->has_pointer_capture() && cancels == 3);
}

void test_native_transfer() {
    MacOsNativeHost host;
    auto* board = [NSPasteboard pasteboardWithUniqueName];
    const auto transfer = host_transfer(host, (__bridge void*)board);
    const TransferData expected{
        {{{"text/plain", {'a', 'b'}}, {"text/html", {'<', 'p', '>'}},
          {"application/x-kova-cells", {0, 2, 0}}}},
        {{{"image/webp", {'R', 'I', 'F', 'F', 0}}, {"image/png", {0x89, 0x50, 0}}}},
    };
    check(transfer.write_clipboard(expected));
    check(board.pasteboardItems.count == 2);
    check([board.pasteboardItems[0].types containsObject:NSPasteboardTypeHTML]);
    check([board.pasteboardItems[1].types containsObject:NSPasteboardTypePNG]);
    transfer.read_clipboard([&](auto data) { check(data == expected); });

    [board clearContents];
    auto* external = [[NSPasteboardItem alloc] init];
    check([external setString:@"Grüße" forType:NSPasteboardTypeString]);
    check([board writeObjects:@[external]]);
    transfer.read_clipboard([](auto data) {
        const std::string utf8 = "Grüße";
        check(data && data->size() == 1 &&
              data->front().formats.at("text/plain") == TransferBytes(utf8.begin(), utf8.end()));
    });
    [board releaseGlobally];
}

void test_native_paint_order() {
    MacOsNativeHost host;
    SimWindow sim({120, 80});
    const auto root = sim.create_node(kNoNode, {});
    NodeSpec overlay;
    overlay.primitive = Overlay;
    const auto top = sim.create_node(root, overlay);
    NodeSpec item;
    item.style.height = 30;
    const auto a = sim.create_node(root, item);
    item.style.order = -1;
    const auto b = sim.create_node(root, item);
    host.apply(sim.commit());
    auto* view = native(host, root);
    check([view.subviews isEqualToArray:@[native(host, b), native(host, a), native(host, top)]],
          "CSS order reaches AppKit's paint and hit-test order");
    check(sim.layout().node(root).first_child == top && sim.layout().node(top).next_sibling == a,
          "logical child order is retained");

    item.style.order = 0;
    sim.set_style(b, item.style);
    host.apply(sim.commit());
    check([view.subviews isEqualToArray:@[native(host, a), native(host, b), native(host, top)]],
          "clearing CSS order restores normal stacking");
}

void test_native_mount_and_parity() {
    Workspace ws;
    check(ws.host.node_count() == 18);
    check_parity(ws);
    const auto accessibility = ws.host.accessibility_tree_json();
    check(accessibility.find("\"label\":\"Refresh\"") != std::string::npos);
    const auto accessibility_json = JsonReader(accessibility).read();
    check(std::holds_alternative<Json::Object>(accessibility_json.value));
    check(!accessibility_json.at("children").items().empty());

    auto* label = (NSTextField*)native(ws.host, ws.title);
    check([label isKindOfClass:NSTextField.class] && !label.editable);
    check([label.stringValue isEqualToString:@"Kova 日本語"]);
    check(ws.host.text_of(ws.title) == "Kova 日本語" && ws.host.text_of(ws.input) == "調べる");
    auto* input = (NSTextField*)native(ws.host, ws.input);
    check([input isKindOfClass:NSTextField.class] && input.editable && input.selectable);
    check(input.acceptsFirstResponder, "editable control can acquire the AppKit field editor");
    check([native(ws.host, ws.image) isKindOfClass:NSImageView.class]);
    for (NodeId node : {ws.canvas, ws.overlay}) {
        NSView* custom = native(ws.host, node);
        check(custom.class != NSView.class && custom.isFlipped);
    }

    check(ws.host.has_visual_effect_backdrop(ws.header));
    auto* backdrop = (NSVisualEffectView*)native(ws.host, ws.header).subviews.firstObject;
    check(backdrop.material == NSVisualEffectMaterialHeaderView);
    check(!backdrop.isAccessibilityElement);
    check([backdrop hitTest:NSMakePoint(5, 5)] == nil);
    check(NSEqualRects(backdrop.frame, native(ws.host, ws.header).bounds));
    for (NodeId id : {ws.canvas, ws.scroll, ws.list}) {
        NSView* view = native(ws.host, id);
        check((ws.sim.layout().node(id).boundary_flags & BOUNDARY_REPAINT_LAYER) != 0);
        check(ws.host.layer_backed(id) && view.wantsLayer && view.layer != nil);
        check(view.layerContentsRedrawPolicy == NSViewLayerContentsRedrawOnSetNeedsDisplay);
    }
    check(native(ws.host, ws.scroll).layer != native(ws.host, ws.input).layer,
          "scroll boundary and its text field have separate backing layers");
    auto* list = (NSScrollView*)native(ws.host, ws.list);
    check(list.documentView.frame.size.height == 96 && list.contentView.bounds.size.height == 72);
}

void test_core_text_cache() {
    constexpr float font_size = 17;
    constexpr float unbounded = std::numeric_limits<float>::infinity();
    constexpr std::string_view text = "office Café 漢字";
    NSAttributedString* attributed = [[NSAttributedString alloc]
        initWithString:@"office Café 漢字"
            attributes:@{NSFontAttributeName : [NSFont systemFontOfSize:font_size]}];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)attributed);
    CGFloat ascent, descent, leading;
    const auto width = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);
    check(CTLineGetGlyphCount(line) > 0 && width > 0);
    CFRelease(line);

    const ShapedText expected{static_cast<float>(width), static_cast<float>(ascent + descent + leading), 1};
    ShapedText engine_result;
    std::thread engine([&] {
        engine_result = MacOsNativeHost::measure_text(text, 0, font_size, unbounded);
    });
    engine.join();
    check(engine_result == expected, "CoreText metrics are available off the AppKit thread");
    check(MacOsNativeHost::measure_text("", 0, font_size, 40) == ShapedText{});
    check(MacOsNativeHost::measure_text("one\r\n二\n", 0, font_size, unbounded).lines == 3);
    check(MacOsNativeHost::measure_text("🦀", 0, font_size, 0).lines == 1);

    // A measurement and render token can request CoreText's tabular figures.
    constexpr auto tabular = kova::ui_host::apple_common::tabular_nums;
    const auto ones = MacOsNativeHost::measure_text("1111", tabular, font_size, unbounded);
    const auto eights = MacOsNativeHost::measure_text("8888", tabular, font_size, unbounded);
    check(ones.w == eights.w && ones.w > 0);

    ShapedTextCache cache(4, MacOsNativeHost::measure_text);
    check(cache.measure(text, 0, font_size, unbounded) == expected);
    check(cache.measure(text, 0, font_size, unbounded) == expected && cache.cache_hits() == 1);
    const auto wrapped = cache.measure(text, 0, font_size, 45.01f);
    check(wrapped.lines > 1 && wrapped.w <= 45 && wrapped.h > expected.h);
    check(cache.measure(text, 0, font_size, 45.24f) == wrapped);
    check(cache.cache_hits() == 2 && cache.cache_misses() == 2);
    ShapedTextCache fallback;
    const auto fingerprint = TextFingerprint::of(text);
    auto native_cursor = cache.shape(text, fingerprint, 0, font_size, unbounded);
    auto fallback_cursor = fallback.shape(text, fingerprint, 0, font_size, unbounded);
    check(native_cursor.bounds() == fallback_cursor.bounds() && native_cursor.bounds() != expected);
    std::array<ShapedGlyph, 32> native_glyphs{}, fallback_glyphs{};
    check(native_cursor.read(native_glyphs) == fallback_cursor.read(fallback_glyphs));
    check(native_cursor.done() && fallback_cursor.done() && native_glyphs == fallback_glyphs);
    check(cache.measure(text, 0, font_size, unbounded) == expected, "cursor metrics use a distinct key");

    LayoutPipeline pipeline({300, 120}, 4, MacOsNativeHost::measure_text);
    const auto root = pipeline.create_node(kNoNode, {});
    NodeSpec spec;
    spec.primitive = Text;
    spec.text = text;
    spec.style.font_size = font_size;
    const auto label = pipeline.create_node(root, spec);
    (void)pipeline.commit();
    check(pipeline.node(label).bounds.h == expected.h);
    const auto& bridge = pipeline.text_measure_bridge();
    check(bridge.cache_misses() == 1, "initial width needs one CoreText measurement");
    const auto hits = bridge.cache_hits();
    for (const float width : {299.75f, 300.0f, 299.75f}) {
        pipeline.resize({width, 120});
        (void)pipeline.commit();
        check(pipeline.node(label).bounds.h == expected.h);
    }
    check(bridge.cache_hits() > hits && bridge.cache_misses() == 2,
          "CoreText measurements are reused at each distinct width");
}

void test_dirty_updates_and_teardown() {
    __weak NSView* removed_row = nil;
    __weak NSView* removed_child = nil;
    __weak NSView* host_view = nil;
    __weak CALayer* removed_layer = nil;
    __weak NSTextField* editable = nil;
    @autoreleasepool {
        Workspace ws;
        host_view = (__bridge NSView*)ws.host.native_view();
        editable = (NSTextField*)native(ws.host, ws.input);
        settled_layout(ws.host);
        const auto initial_layout = layout_flags(host_view);

        auto button = ws.sim.layout().node(ws.button).style;
        button.composite = {1, 0.12f, -0.25f, 0.8f, 16, 12, 0.45f, 0, 0};
        auto input = ws.sim.layout().node(ws.input).style;
        input.composite = {1, 0, 0, 1, 3, 5, 0.74f, 0, 0};
        ws.sim.set_style(ws.button, button);
        ws.sim.set_style(ws.input, input);
        auto batch = ws.sim.commit();
        check(batch.size() == 2 && count_ops(batch, SetComposite) == 2);
        check(ws.sim.last_commit_relayout_nodes() == 0 && ws.sim.last_commit_repaint_layers() == 0);
        ws.host.apply(batch);
        check_composite(native(ws.host, ws.button).layer, button.composite);
        check_composite(native(ws.host, ws.input).layer, input.composite);
        check(layout_flags(host_view) == initial_layout, "composite invalidated AppKit layout");

        ws.sim.scroll_node(ws.scroll, 0, 24);
        batch = ws.sim.last_batch();
        check(batch.size() == 1 && count_ops(batch, SetComposite) == 1);
        ws.host.apply(batch);
        auto* scroll = (NSScrollView*)native(ws.host, ws.scroll);
        check(NSEqualPoints(scroll.contentView.bounds.origin, NSMakePoint(0, 24)));
        check(ws.host.bounds_of(ws.input) == ws.sim.layout().node(ws.input).bounds);
        check_composite(native(ws.host, ws.input).layer, input.composite);
        check(layout_flags(host_view) == initial_layout, "scroll invalidated AppKit layout");

        auto canvas = ws.sim.layout().node(ws.canvas).style;
        canvas.paint = {.bg = 0x1258b980, .border_color = 0xfedcbaee, .shadow = 2, .radius = 8.5f};
        ws.sim.set_style(ws.canvas, canvas);
        batch = ws.sim.commit();
        check(batch.size() == 1 && count_ops(batch, SetPaint) == 1);
        ws.host.apply(batch);
        CALayer* painted = native(ws.host, ws.canvas).layer;
        check_rgba(painted.backgroundColor, {0x12, 0x58, 0xb9, 0x80});
        check_rgba(painted.borderColor, {0xfe, 0xdc, 0xba, 0xee});
        check(painted.cornerRadius == 8.5 && painted.shadowOpacity == 0.22f);
        check(layout_flags(host_view) == initial_layout, "layer paint invalidated AppKit layout");

        canvas.repaint_boundary = false;
        ws.sim.set_style(ws.canvas, canvas);
        batch = ws.sim.commit();
        check(batch.size() == 0, "Canvas keeps its implicit repaint boundary");
        check(native(ws.host, ws.canvas).layer == painted && ws.host.layer_backed(ws.canvas));
        check(native(ws.host, ws.canvas).layerContentsRedrawPolicy == NSViewLayerContentsRedrawOnSetNeedsDisplay);

        auto image = ws.sim.layout().node(ws.image).style;
        image.repaint_boundary = true;
        ws.sim.set_style(ws.image, image);
        batch = ws.sim.commit();
        check(batch.size() == 1 && count_ops(batch, SetRepaintLayer) == 1);
        ws.host.apply(batch);
        NSView* image_view = native(ws.host, ws.image);
        check(image_view.layerContentsRedrawPolicy == NSViewLayerContentsRedrawOnSetNeedsDisplay);
        CALayer* image_layer = image_view.layer;
        image.repaint_boundary = false;
        ws.sim.set_style(ws.image, image);
        batch = ws.sim.commit();
        check(batch.size() == 1 && count_ops(batch, SetRepaintLayer) == 1);
        ws.host.apply(batch);
        check(image_view.layer == image_layer && ws.host.layer_backed(ws.image));
        check(image_view.layerContentsRedrawPolicy != NSViewLayerContentsRedrawOnSetNeedsDisplay);

        // Apply a copied, unaligned batch and overwrite its bytes immediately.
        const std::string updated = "検索 Montréal 🦀";
        ws.sim.set_text(ws.input, updated);
        ws.sim.set_text(ws.title, "Updated title");
        batch = ws.sim.commit();
        check(batch.size() == 2 && count_ops(batch, SetText) == 2);
        std::vector<std::byte> wire(batch.bytes().size() + 1);
        std::ranges::copy(batch.bytes(), wire.begin() + 1);
        ws.host.apply(MountBatch{std::span{wire}.subspan(1)});
        std::ranges::fill(wire, std::byte{0});
        check(ws.host.text_of(ws.input) == updated);
        check([editable.stringValue isEqualToString:@"検索 Montréal 🦀"]);
        check(ws.host.text_of(ws.title) == "Updated title");

        button.width = 94;
        button.border_width = 2;
        ws.sim.set_style(ws.button, button);
        batch = ws.sim.commit();
        check(count_ops(batch, SetBounds) > 0);
        ws.host.apply(batch);
        check(native(ws.host, ws.button).layer.borderWidth == 2);
        check_composite(native(ws.host, ws.button).layer, button.composite);

        NSView* stable = native(ws.host, ws.third);
        ws.sim.reorder_children(ws.list, std::array{ws.third, ws.first, ws.second});
        batch = ws.sim.commit();
        check(count_ops(batch, MoveNode) == 1);
        ws.host.apply(batch);
        auto* list = (NSScrollView*)native(ws.host, ws.list);
        @autoreleasepool {
            check(list.documentView.subviews.firstObject == stable && native(ws.host, ws.third) == stable);
        }
        check_parity(ws);

        @autoreleasepool {
            removed_row = native(ws.host, ws.second);
            removed_layer = removed_row.layer;
            removed_child = native(ws.host, ws.file_name);
            ws.sim.remove_node(ws.second);
            batch = ws.sim.commit();
            check(count_ops(batch, RemoveNode) == 1);
            ws.host.apply(batch);
            check(list.documentView.subviews.count == 2);
            check_parity(ws);
            [CATransaction flush];
        }
        check(removed_row == nil && removed_child == nil && removed_layer == nil,
              "removed native subtree and backing layer must be released");
        check(ws.host.node_count() == 16 && ws.host.text_of(ws.input) == updated);
    }
    check(host_view == nil && editable == nil, "destroying the host releases the native hierarchy");
}

void test_spring_120hz() {
    Workspace ws;
    constexpr double dt = 1.0 / 120;
    ws.host.set_spring(ws.canvas, MacOsNativeHost::Spring{});
    CALayer* layer = native(ws.host, ws.canvas).layer;
    const auto bounds = ws.host.bounds_of(ws.canvas);
    auto style = ws.sim.layout().node(ws.canvas).style;
    const auto initial = style.composite;
    style.composite = {1.1f, 0.1f, 0, 0.9f, 64, 40, 0.4f, 0, 0};
    ws.sim.set_style(ws.canvas, style);
    auto batch = ws.sim.commit();
    check(batch.size() == 1 && count_ops(batch, SetComposite) == 1);
    settled_layout(ws.host);
    NSView* view = (__bridge NSView*)ws.host.native_view();
    const auto initial_layout = layout_flags(view);
    ws.host.apply(batch);
    check_composite(layer, initial);
    check(ws.host.step_animations(0));

    double last_x = 0;
    float last_opacity = 1;
    int frames = 0;
    bool running;
    do {
        running = ws.host.step_animations(dt);
        const double x = layer.affineTransform.tx;
        const float opacity = layer.opacity;
        check(x > last_x && x <= style.composite.tx);
        check(opacity <= last_opacity && opacity >= style.composite.opacity);
        check(x - last_x < 6, "120 Hz updates are incremental");
        last_x = x;
        last_opacity = opacity;
        ++frames;
        check(layout_flags(view) == initial_layout, "spring step invalidated AppKit layout");
    } while (running && frames < 120);
    check(!running && frames > 20 && frames < 120);
    check(ws.host.bounds_of(ws.canvas) == bounds);
    check_composite(layer, style.composite);

    style.composite.tx = 80;
    ws.sim.set_style(ws.canvas, style);
    ws.host.apply(ws.sim.commit());
    check(ws.host.step_animations(dt));
    const auto before_retarget = layer.transform;
    style.composite.tx = 12;
    ws.sim.set_style(ws.canvas, style);
    ws.host.apply(ws.sim.commit());
    check(CATransform3DEqualToTransform(before_retarget, layer.transform));
    ws.host.set_spring(ws.canvas, std::nullopt);
    check_composite(layer, style.composite);
    check(!ws.host.step_animations(dt));

    ws.host.set_spring(ws.canvas, MacOsNativeHost::Spring{});
    style.composite.opacity = 1;
    ws.sim.set_style(ws.canvas, style);
    ws.host.apply(ws.sim.commit());
    check(ws.host.step_animations(dt));
    ws.sim.remove_node(ws.canvas);
    ws.host.apply(ws.sim.commit());
    check(!ws.host.step_animations(dt), "removal retires running animations");
}

void test_non_activating_confirmation_preserves_focus() {
    @autoreleasepool {
        MacOsNativeHost host;
        NSView* content = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 420, 260)];
        NSWindow* human = make_human_window(NSMakeRect(0, 0, 420, 260), content);
        NSTextField* field = [[NSTextField alloc] initWithFrame:NSMakeRect(20, 190, 260, 28)];
        field.editable = YES;
        field.selectable = YES;
        [content addSubview:field];
        check([human makeFirstResponder:field]);
        NSTextView* editor = (NSTextView*)[field currentEditor];
        check(editor != nil);
        [editor setMarkedText:@"確認" selectedRange:NSMakeRange(2, 0)
             replacementRange:NSMakeRange(NSNotFound, 0)];
        [editor setSelectedRange:NSMakeRange(2, 0)];
        NSResponder* responder = human.firstResponder;
        const NSRange marked = editor.markedRange;
        const NSRange selected = editor.selectedRange;

        host.show_panel();
        auto* host_panel = (__bridge NSWindow*)host.native_panel();
        check([host_panel isKindOfClass:NSPanel.class]);
        check(host.panel_non_activating());
        check((host_panel.styleMask & NSWindowStyleMaskNonactivatingPanel) != 0);
        check(![host_panel canBecomeKeyWindow]);
        check(!host.panel_can_become_key_window());
        check(human.firstResponder == responder);
        check(host.is_human_editing(), "agent panel hid the human key-window editor");
        check(host.has_marked_text(), "agent panel hid the human key-window composition");

        size_t resolutions = 0;
        bool approved = false;
        size_t superseded_resolutions = 0;
        bool superseded_approved = true;
        host.present_confirmation("First prompt", [&](bool value) {
            ++superseded_resolutions;
            superseded_approved = value;
        });
        host.present_confirmation("Delete this project member?", [&](bool value) {
            ++resolutions;
            approved = value;
        });
        check(superseded_resolutions == 1 && !superseded_approved,
              "replacing a confirmation must deny the prior prompt once");
        auto* panel = (__bridge NSWindow*)host.native_confirmation_panel();
        check([panel isKindOfClass:NSPanel.class]);
        check((panel.styleMask & NSWindowStyleMaskNonactivatingPanel) != 0);
        check(![panel canBecomeKeyWindow]);
        check(!host.confirmation_can_become_key_window());
        check(host.confirmation_visible());
        check(host.confirmation_prompt() == "Delete this project member?");
        check(!panel.isKeyWindow, "agent confirmation stole key status");
        check(human.firstResponder == responder, "agent confirmation stole firstResponder");
        check(editor.hasMarkedText && NSEqualRanges(editor.markedRange, marked) &&
                  NSEqualRanges(editor.selectedRange, selected),
              "agent confirmation changed the human IME state");

        host.resolve_confirmation(true);
        check(resolutions == 1 && approved);
        check(!host.confirmation_visible());
        check(human.firstResponder == responder);
        check([human makeFirstResponder:nil]);
        check([human makeFirstResponder:field]);
        [human close];
    }

    @autoreleasepool {
        MacOsNativeHost host(MacOsHostOptions{.non_activating_panel = false});
        host.present_confirmation("Always non-activating", [](bool) {});
        auto* panel = (__bridge NSWindow*)host.native_confirmation_panel();
        check((panel.styleMask & NSWindowStyleMaskNonactivatingPanel) != 0);
        check(![panel canBecomeKeyWindow]);
        check(!host.confirmation_can_become_key_window());
        host.dismiss_confirmation();
    }

    @autoreleasepool {
        auto host = std::make_unique<MacOsNativeHost>();
        size_t superseded = 0;
        host->present_confirmation("First prompt", [&](bool approved) {
            check(!approved);
            ++superseded;
            host.reset();
        });
        host->present_confirmation("Replacement prompt", [](bool) {});
        check(host == nullptr && superseded == 1,
              "confirmation replacement touched a destroyed host");
    }
}

void test_ime_and_selection_survive_agent_updates() {
    @autoreleasepool {
        Workspace ws;
        const NodeId notes = add(ws.sim, ws.root, Input, Role::TextBox, "Notes", 180, 30, "other");
        ws.host.apply(ws.sim.commit());

        NSView* content = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 420, 360)];
        NSWindow* human = make_human_window(NSMakeRect(0, 0, 420, 360), content);
        ws.host.attach_to_view((__bridge void*)content);
        auto* focused = (NSTextField*)native(ws.host, ws.input);
        ws.host.show_panel();
        auto* panel = (__bridge NSWindow*)ws.host.native_panel();
        check(panel != nil);
        check(((__bridge NSView*)ws.host.native_view()).superview == content,
              "accessory panel reparented the embedded host root");
        [human makeFirstResponder:focused];
        NSTextView* editor = (NSTextView*)[focused currentEditor];
        check(editor != nil);
        [editor setMarkedText:@"設定中" selectedRange:NSMakeRange(3, 0)
             replacementRange:NSMakeRange(NSNotFound, 0)];
        [editor setSelectedRange:NSMakeRange(1, 2)];
        const NSResponder* responder = human.firstResponder;
        const NSRange marked = editor.markedRange;
        const NSRange selected = editor.selectedRange;
        const std::string editor_before = editor.string.UTF8String;

        auto wider = ws.sim.layout().node(ws.input).style;
        wider.width = 188;
        wider.paint.bg = 0x102030ff;
        ws.sim.set_style(ws.input, wider);
        ws.sim.set_text(ws.title, "Agent-updated heading");
        ws.sim.set_text(notes, "other control updated");
        ws.host.apply(ws.sim.commit());
        check(human.firstResponder == responder, "unrelated update changed firstResponder");
        check(editor.hasMarkedText && NSEqualRanges(editor.markedRange, marked) &&
                  NSEqualRanges(editor.selectedRange, selected),
              "unrelated update changed IME or selection");
        check(editor.string.UTF8String == editor_before);
        check(ws.host.is_human_editing() && ws.host.has_marked_text());
        check(ws.host.focused_editing_node() == ws.input);

        // Updates to the human-focused control are held until editing ends.
        ws.sim.set_text(ws.input, "Agent project");
        ws.host.apply(ws.sim.commit());
        check(ws.host.deferred_text_updates() == 1);
        check(![focused.stringValue isEqualToString:@"Agent project"],
              "deferred text was written into the active field editor");
        check(editor.hasMarkedText && NSEqualRanges(editor.markedRange, marked) &&
                  NSEqualRanges(editor.selectedRange, selected),
              "focused text replacement cancelled the composition");
        check(human.firstResponder == responder);

        ws.host.set_human_editing(true);
        check(ws.host.human_editing() && ws.host.is_human_editing());
        ws.host.set_human_editing(false);
        check(ws.host.is_human_editing(), "active field editor must still guard the human");

        [editor insertText:@"設定中" replacementRange:editor.markedRange];
        check([human makeFirstResponder:nil]);
        check([human makeFirstResponder:native(ws.host, notes)]);
        ws.host.flush_deferred_text();
        check(ws.host.deferred_text_updates() == 0);
        check([focused.stringValue isEqualToString:@"Agent project"]);
        check([native(ws.host, notes) isKindOfClass:NSTextField.class]);

        // A standalone NSTextView uses the same active-editor guard.
        NSTextView* standalone = [[NSTextView alloc] initWithFrame:NSMakeRect(10, 10, 180, 80)];
        [content addSubview:standalone];
        check([human makeFirstResponder:standalone]);
        [standalone setMarkedText:@"入力" selectedRange:NSMakeRange(2, 0)
                replacementRange:NSMakeRange(NSNotFound, 0)];
        [standalone setSelectedRange:NSMakeRange(1, 1)];
        const NSResponder* standalone_responder = human.firstResponder;
        const NSRange standalone_marked = standalone.markedRange;
        const NSRange standalone_selected = standalone.selectedRange;
        ws.sim.set_text(ws.title, "Another heading update");
        ws.host.apply(ws.sim.commit());
        check(human.firstResponder == standalone_responder);
        check(standalone.hasMarkedText &&
                  NSEqualRanges(standalone.markedRange, standalone_marked) &&
                  NSEqualRanges(standalone.selectedRange, standalone_selected));
        check(ws.host.is_human_editing() && ws.host.has_marked_text());
        [human close];

        ws.host.attach_to_view(nullptr);
        ws.host.show_panel();
        check(((__bridge NSView*)ws.host.native_view()).superview == panel.contentView,
              "explicit detach did not allow panel presentation");
        ws.host.hide_panel();
    }
}

void test_agent_settings_fixture_parity() {
    @autoreleasepool {
        const std::string manifest_text = read_text(
            "conformance/fixtures/settings_page.agent.v1.json");
        auto manifest_json = JsonReader(manifest_text).read();
        std::map<std::string, std::pair<AgentNodeDescriptor,
                                        std::optional<AgentPolicy>>> descriptors;
        for (const auto& node : manifest_json.at("nodes").items()) {
            std::optional<AgentPolicy> output_mask;
            auto descriptor = parse_descriptor(node, output_mask);
            descriptors.emplace(descriptor_key(descriptor),
                                std::make_pair(std::move(descriptor), output_mask));
        }

        const std::string expected_text = read_text(
            "conformance/fixtures/settings_snapshot.expected.json");
        auto expected = JsonReader(expected_text).read();
        MacOsAgentBridge bridge;
        size_t visible = 0;
        std::vector<std::shared_ptr<MacOsAgentState>> states;
        for (const auto& entry : expected.at("entries").items()) {
            if (entry.at("component").text() == "closed") continue;
            ++visible;
            const auto found = descriptors.find(entry_key(entry));
            check(found != descriptors.end(), "expected snapshot entry lacked a descriptor");
            const auto& [descriptor, output_mask] = found->second;
            auto state = std::make_shared<MacOsAgentState>();
            const auto label = descriptor.label;
            std::string raw;
            if (label == "API token") raw = "fixture-token-initial";
            else if (label == "Billing email") raw = "billing@example.invalid";
            else if (const auto& value = entry.at("value");
                     std::holds_alternative<std::string>(value.value)) {
                raw = value.text();
            }
            if (!raw.empty()) {
                if (descriptor.value_domain.kind == AgentDomainKind::ClosedItems ||
                    descriptor.value_domain.kind == AgentDomainKind::Text) {
                    state->value = text_value(raw);
                } else if (descriptor.value_domain.kind == AgentDomainKind::Bool) {
                    state->value = Literal{CodecId::Bool, raw == "true" ? 1u : 0u, {}};
                }
            }
            if (entry.at("is_set").flag()) state->is_set = true;
            if (entry.at("is_open").flag()) state->is_open = true;
            states.push_back(state);
            MacOsAgentMount binding;
            binding.descriptor = descriptor;
            binding.output_mask = output_mask;
            binding.read = [state] { return *state; };
            binding.dispatch = [](const auto&) { return MacOsAgentDispatch{true, {}}; };
            bridge.mount(std::move(binding));
        }

        JsonReply reply(bridge.snapshot());
        check(reply.items().size() == visible, "Settings snapshot entry count diverged");
        for (const auto& entry : expected.at("entries").items()) {
            if (entry.at("component").text() == "closed") continue;
            const Json* actual = nullptr;
            for (const auto& candidate : reply.items()) {
                if (entry_key(candidate) == entry_key(entry)) {
                    actual = &candidate;
                    break;
                }
            }
            check(actual != nullptr, "Settings snapshot omitted a visible entry");
            check(actual->at("component").text() == entry.at("component").text());
            check(actual->at("policy_kind").text() == entry.at("policy_kind").text());
            check(json_equal(actual->at("actions"), entry.at("actions")),
                  "Settings action projection diverged");
            if (entry.at("value").source.size()) {
                check(json_equal(actual->at("value"), entry.at("value")),
                      "Settings value projection diverged");
            }
            if (entry.at("items").source.size()) {
                check(json_equal(actual->at("items"), entry.at("items")),
                      "Settings closed-domain projection diverged");
            }
            if (entry.at("is_set").source.size()) {
                check(actual->at("is_set").flag() == entry.at("is_set").flag());
            }
            if (entry.at("filled").source.size()) {
                check(actual->at("filled").flag() == entry.at("filled").flag());
            }
        }
        check(reply.wire.find("fixture-token-initial") == std::string::npos);
        check(reply.wire.find("billing@example.invalid") == std::string::npos);
        check(reply.entry("API token")->at("value").text() == "[redacted]");
        check(reply.entry("Billing email")->at("value").text() == "[redacted]");
        check(reply.entry("Reset project")->at("actions").items().empty());
    }
}

void test_agent_actions_policies_and_generations() {
    @autoreleasepool {
        const std::string manifest_text = read_text(
            "conformance/fixtures/settings_page.agent.v1.json");
        auto manifest_json = JsonReader(manifest_text).read();
        std::map<std::string, AgentNodeDescriptor> descriptors;
        for (const auto& node : manifest_json.at("nodes").items()) {
            std::optional<AgentPolicy> ignored;
            auto descriptor = parse_descriptor(node, ignored);
            descriptors.emplace(descriptor_key(descriptor), std::move(descriptor));
        }
        const auto& project = descriptors.at("General\x1f" "Project name");
        const auto& secret = descriptors.at("General\x1f" "API token");
        const auto& redact = descriptors.at("General\x1f" "Billing email");
        const auto& deny = descriptors.at("General\x1f" "Reset project");
        const auto& confirm = descriptors.at(
            "Members\x1f" "Member actions\x1f" "Delete member");
        const auto& tabs = descriptors.at("Settings");
        const auto& hidden = descriptors.at("General\x1f" "Recovery codes");

        struct Field {
            MacOsAgentState state;
            size_t writes = 0;
            MacOsAgentHandle handle;
        };
        Field project_field{.state = {.value = text_value("Kova UI")}};
        Field secret_field{.state = {.value = text_value("fixture-token-initial")}};
        Field redact_field{.state = {.value = text_value("billing@example.invalid"),
                                     .is_set = true}};
        Field deny_field;
        Field confirm_field;
        Field tabs_field{.state = {.value = text_value("general")}};
        Field hidden_field;

        MacOsNativeHost host;
        MacOsAgentBridge bridge(&host);
        std::string confirmation_prompt;
        size_t confirmations = 0;
        bridge.set_options({
            .confirm = [&](std::string_view prompt, const auto&) {
                confirmation_prompt = std::string(prompt);
                ++confirmations;
                return MacOsAgentDecision::Allow;
            },
        });

        const auto bind = [&](Field& field, const AgentNodeDescriptor& descriptor,
                              std::string row_text = {},
                              std::optional<MacOsAgentHandle> parent = std::nullopt) {
            MacOsAgentMount binding;
            binding.descriptor = descriptor;
            binding.parent = parent;
            binding.row_text = row_text.empty() ? std::function<std::string()>{}
                : [row_text = std::move(row_text)] { return row_text; };
            binding.read = [&field] { return field.state; };
            binding.dispatch = [&field](const MacOsAgentInvocation& invocation) {
                ++field.writes;
                ++field.state.version;
                if (invocation.action == "clear") field.state.value.reset();
                else if (!invocation.args.empty()) field.state.value = invocation.args.front();
                if (invocation.action == "open") field.state.is_open = true;
                return MacOsAgentDispatch{true, {}};
            };
            field.handle = bridge.mount(std::move(binding));
            return field.handle;
        };
        bind(project_field, project);
        bind(secret_field, secret);
        bind(redact_field, redact);
        bind(deny_field, deny);
        bind(confirm_field, confirm, "Mateo Cruz");
        bind(tabs_field, tabs);
        const auto hidden_handle = bind(hidden_field, hidden);

        JsonReply before(bridge.snapshot());
        check(before.entry("Recovery codes") == nullptr, "Hidden descriptor leaked");
        check(before.entry("Delete member")->at("confirmation_prompt").text() ==
                  "Delete this project member?");
        check(before.wire.find("fixture-token-initial") == std::string::npos);
        auto query = JsonReader(bridge.query(R"({"text":"Project name"})")).read();
        check(query.at("entries").items().size() == 1);
        check(query.at("entries").items()[0].at("label").text() == "Project name");
        query = JsonReader(bridge.query(R"({"text":"Recovery"})")).read();
        check(query.at("entries").items().empty());
        const std::string hidden_ref = "c" + std::to_string(hidden_handle.generation);
        JsonReply hidden_within(bridge.query(
            "{\"within\":\"" + hidden_ref + "\"}"));
        JsonReply missing_within(bridge.query(R"({"within":"c0"})"));
        check(hidden_within.wire == missing_within.wire);
        check(hidden_within.at("code").text() == "stale_ref");
        JsonReply hidden_object_within(bridge.query(
            "{\"within\":{\"idx\":" + std::to_string(hidden_handle.idx) +
            ",\"generation\":" + std::to_string(hidden_handle.generation) + "}}"));
        JsonReply missing_object_within(bridge.query(
            R"({"within":{"idx":999,"generation":999999}})"));
        check(hidden_object_within.wire == missing_object_within.wire);
        check(hidden_object_within.at("code").text() == "stale_ref");
        JsonReply hidden_exact(bridge.act(
            "{\"steps\":[{\"ref\":\"" + hidden_ref +
            "\",\"action\":\"set_value\",\"args\":[\"x\"]}]}"));
        JsonReply missing_exact(bridge.act(
            R"({"steps":[{"ref":"c999999","action":"set_value","args":["x"]}]})"));
        check(hidden_exact.code() == "stale_ref" && missing_exact.code() == "stale_ref");
        JsonReply hidden_object_exact(bridge.act(
            "{\"steps\":[{\"ref\":{\"idx\":" + std::to_string(hidden_handle.idx) +
            ",\"generation\":" + std::to_string(hidden_handle.generation) +
            "},\"action\":\"set_value\",\"args\":[\"x\"]}]}"));
        JsonReply missing_object_exact(bridge.act(
            R"({"steps":[{"ref":{"idx":999,"generation":999999},"action":"set_value","args":["x"]}]})"));
        check(hidden_object_exact.code() == "stale_ref" &&
              missing_object_exact.code() == "stale_ref" &&
              hidden_field.writes == 0);

        JsonReply invalid(bridge.act(R"({"steps":[
            {"ref":"General > Project name","action":"set_value","args":["Would apply"]},
            {"ref":"Settings","action":"set_value","args":["bogus"]}]})"));
        check(invalid.code() == "invalid_structure");
        check(invalid.at("failed_step").at("index").number<size_t>() == 1);
        check(invalid.at("steps").items().empty());
        check(project_field.writes == 0 && tabs_field.writes == 0);
        check(bridge.act(R"({"steps":[{"ref":"Settings","action":"set_value","args":["bogus"]}]})")
                  .find("\"code\":\"invalid_structure\"") != std::string::npos);

        JsonReply denied(bridge.act(
            R"({"steps":[{"ref":"General > Reset project","action":"press","args":[]}]})"));
        check(denied.code() == "policy_denied" && denied.at("steps").items().empty());

        JsonReply secret_expect(bridge.act(
            R"({"steps":[{"ref":"General > API token","action":"expect","args":["fixture-token-initial"]}]})"));
        check(secret_expect.code() == "policy_denied" && secret_field.writes == 0);
        JsonReply secret_write(bridge.act(
            R"({"steps":[{"ref":"General > API token","action":"set_value","args":["new-secret"]}]})"));
        check(secret_write.at("ok").flag() && secret_field.writes == 1);
        check(secret_write.wire.find("new-secret") == std::string::npos);
        check(secret_write.wire.find("fixture-token-initial") == std::string::npos);
        JsonReply secret_after(bridge.snapshot());
        check(secret_after.wire.find("new-secret") == std::string::npos);
        check(secret_after.entry("API token")->at("value").text() == "[redacted]");
        JsonReply secret_clear(bridge.act(
            R"({"steps":[{"ref":"General > API token","action":"clear","args":[]}]})"));
        check(secret_clear.at("ok").flag() && secret_field.writes == 2);
        check(secret_clear.wire.find("[redacted]") != std::string::npos);

        AgentNodeDescriptor secret_actions = project;
        secret_actions.template_id = 901;
        secret_actions.structural_slot_id = 1;
        secret_actions.label = "Secret action";
        secret_actions.policy_kind = AgentPolicy::Secret;
        secret_actions.confirmation_prompt.clear();
        secret_actions.actions.push_back({"press", kNoIndex, {}});
        Field secret_action_field{.state = {.value = text_value("hidden-action")}};
        const auto secret_action_handle = bind(secret_action_field, secret_actions);
        JsonReply secret_action_snapshot(bridge.snapshot());
        const Json* secret_action_entry = secret_action_snapshot.entry("Secret action");
        check(secret_action_entry != nullptr);
        check(std::ranges::none_of(secret_action_entry->at("actions").items(),
                                   [](const Json& action) {
                                       return action.text() == "press";
                                   }),
              "Secret action serialization exposed a direct action");
        JsonReply secret_direct(bridge.act(
            "{\"steps\":[{\"ref\":\"c" +
            std::to_string(secret_action_handle.generation) +
            "\",\"action\":\"press\",\"args\":[]}]}"));
        check(secret_direct.code() == "policy_denied" &&
                  secret_direct.at("steps").items().empty() &&
                  secret_action_field.writes == 0,
              "Secret direct action bypassed the blind-write allowlist");

        JsonReply redact_predicate(bridge.act(
            R"({"steps":[{"ref":"General > Billing email","action":"expect","args":["is_set"]}]})"));
        check(redact_predicate.at("ok").flag());
        check(!redact_predicate.at("steps").items()[0].at("committed").flag());
        check(redact_predicate.at("values").source.find("[redacted]") != std::string_view::npos);
        JsonReply redact_raw(bridge.act(
            R"({"steps":[{"ref":"General > Billing email","action":"expect","args":["billing@example.invalid"]}]})"));
        check(redact_raw.code() == "policy_denied");

        JsonReply confirmed(bridge.act(R"({"steps":[
            {"ref":"Mateo Cruz","action":"press","args":[]}]})"));
        check(confirmed.at("ok").flag() && confirm_field.writes == 1);
        check(confirmations == 1 && confirmation_prompt == "Delete this project member?");

        host.set_human_editing(true);
        JsonReply guarded(bridge.act(
            R"({"steps":[{"ref":"General > Project name","action":"set_value","args":["agent"]}]})"));
        check(guarded.code() == "human_editing" && project_field.writes == 0);
        host.set_human_editing(false);

        JsonReply old_snapshot(bridge.snapshot());
        const std::string old_ref = old_snapshot.entry("Project name")->at("ref").text();
        const auto old_handle = project_field.handle;
        check(bridge.unmount(old_handle));
        const auto next_handle = bind(project_field, project);
        check(next_handle.idx == old_handle.idx && next_handle.generation != old_handle.generation);
        JsonReply stale(bridge.act("{\"steps\":[{\"ref\":\"" + old_ref +
            R"(","action":"set_value","args":["stale"]}]})"));
        check(stale.code() == "stale_ref" && stale.at("steps").items().empty());
        JsonReply descriptor_ref(bridge.act(
            R"({"steps":[{"ref":"d:2:1","action":"set_value","args":["stale"]}]})"));
        check(descriptor_ref.code() == "stale_ref");
        JsonReply current(bridge.act(
            R"({"steps":[{"ref":"General > Project name","action":"set_value","args":["current"]}]})"));
        check(current.at("ok").flag());

        AgentNodeDescriptor sensitive = project;
        sensitive.origin = AgentValueOrigin::Sensitive;
        sensitive.policy_kind = AgentPolicy::Allow;
        bool sensitive_rejected = false;
        try {
            MacOsAgentMount binding;
            binding.descriptor = sensitive;
            bridge.mount(std::move(binding));
        } catch (const std::invalid_argument& error) {
            sensitive_rejected = std::string_view(error.what()) == "E_UI_SENSITIVE_EXPOSED";
        }
        check(sensitive_rejected, "sensitive descriptor with Allow was accepted");

        AgentNodeDescriptor scoped_parent;
        scoped_parent.template_id = 900;
        scoped_parent.structural_slot_id = 1;
        scoped_parent.component_kind = "section";
        scoped_parent.label = "Security";
        scoped_parent.policy_kind = AgentPolicy::Confirm;
        scoped_parent.confirmation_prompt = "Approve security changes?";
        const auto parent = bridge.mount(MacOsAgentMount{.descriptor = scoped_parent});
        AgentNodeDescriptor scoped = project;
        scoped.template_id = 900;
        scoped.structural_slot_id = 2;
        scoped.label = "Scoped project";
        scoped.section_chain = {"Security"};
        scoped.policy_kind = AgentPolicy::Allow;
        scoped.confirmation_prompt.clear();
        Field scoped_field{.state = {.value = text_value("initial")}};
        bind(scoped_field, scoped, {}, parent);
        const auto confirmations_before = confirmations;
        JsonReply scoped_result(bridge.act(R"({"steps":[
            {"ref":"Security > Scoped project","action":"set_value","args":["scoped"]}]})"));
        check(scoped_result.at("ok").flag() && scoped_field.writes == 1);
        check(confirmations == confirmations_before + 1);
        check(confirmation_prompt == "Approve security changes?");

        const auto scoped_child = scoped_field.handle;
        check(bridge.unmount(parent));
        check(!bridge.is_live(scoped_child), "unmounting a parent left a live descendant");
        const auto replacement_parent = bridge.mount(MacOsAgentMount{.descriptor = scoped_parent});
        check(replacement_parent.idx == parent.idx &&
                  replacement_parent.generation != parent.generation);
        bool stale_parent_rejected = false;
        try {
            MacOsAgentMount binding;
            binding.descriptor = scoped;
            binding.parent = parent;
            bridge.mount(std::move(binding));
        } catch (const std::invalid_argument& error) {
            stale_parent_rejected = std::string_view(error.what()) == "stale agent parent";
        }
        check(stale_parent_rejected, "mount accepted a stale parent handle");
        JsonReply stale_within(bridge.query(
            "{\"within\":\"c" + std::to_string(parent.generation) + "\"}"));
        check(stale_within.at("code").text() == "stale_ref");
        JsonReply replacement_within(bridge.query(
            "{\"within\":\"c" + std::to_string(replacement_parent.generation) + "\"}"));
        check(replacement_within.at("entries").items().empty(),
              "retired descendants survived under a replacement parent");

        AgentNodeDescriptor masked_failure = project;
        masked_failure.template_id = 902;
        masked_failure.structural_slot_id = 1;
        masked_failure.label = "Masked failure";
        masked_failure.policy_kind = AgentPolicy::Redact;
        Field masked_failure_field{.state = {.value = text_value("private-state")}};
        MacOsAgentMount masked_failure_mount;
        masked_failure_mount.descriptor = masked_failure;
        masked_failure_mount.read = [&masked_failure_field] {
            return masked_failure_field.state;
        };
        masked_failure_mount.dispatch = [&masked_failure_field](const auto&) {
            ++masked_failure_field.writes;
            return MacOsAgentDispatch{false, "raw-dispatch-detail"};
        };
        const auto masked_failure_handle = bridge.mount(std::move(masked_failure_mount));
        JsonReply masked_failure_reply(bridge.act(
            "{\"steps\":[{\"ref\":\"c" +
            std::to_string(masked_failure_handle.generation) +
            "\",\"action\":\"set_value\",\"args\":[\"next\"]}]}"));
        check(masked_failure_reply.code() == "validation_failed");
        check(masked_failure_reply.at("failed_step").at("diagnostic").text() == "[redacted]");
        check(masked_failure_reply.wire.find("raw-dispatch-detail") == std::string::npos,
              "masked dispatch failure exposed raw diagnostics");

        bridge.set_options({});
        JsonReply prompt(bridge.act(R"({"steps":[
            {"ref":"Mateo Cruz","action":"press","args":[]}]})"));
        check(prompt.code() == "approval_denied");
        check(host.confirmation_visible());
        check(host.confirmation_prompt() == "Delete this project member?");
        check(!host.confirmation_can_become_key_window());
        host.dismiss_confirmation();
        check(!host.confirmation_visible());
    }
}

void test_agent_expect_authorization_and_disclosures() {
    @autoreleasepool {
        MacOsNativeHost host;
        MacOsAgentBridge bridge(&host);
        size_t confirmations = 0;
        bridge.set_options({
            .confirm = [&](std::string_view, const auto&) {
                ++confirmations;
                return MacOsAgentDecision::Allow;
            },
        });

        AgentNodeDescriptor guarded;
        guarded.template_id = 1000;
        guarded.structural_slot_id = 1;
        guarded.component_kind = "input";
        guarded.label = "Guarded input";
        guarded.section_chain = {"Security"};
        guarded.value_domain.kind = AgentDomainKind::Text;
        guarded.policy_kind = AgentPolicy::Confirm;
        guarded.confirmation_prompt = "Approve guarded input?";
        guarded.actions.push_back({"set_value", kNoIndex, {CodecId::GermanString24}});

        struct Field {
            MacOsAgentState state;
            size_t writes = 0;
        };
        const auto mount_field = [&](const AgentNodeDescriptor& descriptor, Field& field,
                                     std::optional<MacOsAgentHandle> parent = std::nullopt) {
            MacOsAgentMount binding;
            binding.descriptor = descriptor;
            binding.parent = parent;
            binding.read = [&field] { return field.state; };
            binding.dispatch = [&field](const MacOsAgentInvocation& invocation) {
                ++field.writes;
                ++field.state.version;
                if (!invocation.args.empty()) field.state.value = invocation.args.front();
                return MacOsAgentDispatch{true, {}};
            };
            return bridge.mount(std::move(binding));
        };
        const auto exact_ref = [](MacOsAgentHandle handle) {
            return "c" + std::to_string(handle.generation);
        };
        const auto set_request = [](const std::string& ref, std::string_view value) {
            return "{\"steps\":[{\"ref\":\"" + ref +
                "\",\"action\":\"set_value\",\"args\":[\"" + std::string(value) + "\"]}]}";
        };

        Field guarded_field{.state = {.value = text_value("initial")}};
        const auto guarded_handle = mount_field(guarded, guarded_field);
        JsonReply guarded_expect(bridge.act(
            "{\"steps\":[{\"ref\":\"" + exact_ref(guarded_handle) +
            "\",\"action\":\"expect\",\"args\":[\"initial\"]}]}"));
        check(guarded_expect.code() == "policy_denied");
        check(confirmations == 0 && guarded_field.writes == 0);
        check(!host.confirmation_visible(),
              "guarded assertion presented approval UI without authorization");

        size_t expect_authorizations = 0;
        bridge.set_options({
            .confirm = [&](std::string_view, const auto&) {
                ++confirmations;
                return MacOsAgentDecision::Allow;
            },
            .authorize_expect = [&](const MacOsAgentInvocation& invocation) {
                ++expect_authorizations;
                check(invocation.action == "expect" && invocation.target == guarded_handle);
                return true;
            },
        });
        JsonReply authorized_expect(bridge.act(
            "{\"steps\":[{\"ref\":\"" + exact_ref(guarded_handle) +
            "\",\"action\":\"expect\",\"args\":[\"initial\"]}]}"));
        check(authorized_expect.at("ok").flag());
        check(!authorized_expect.at("steps").items()[0].at("committed").flag());
        check(expect_authorizations == 1 && confirmations == 0 &&
                  guarded_field.writes == 0);

        struct Disclosure {
            bool open = false;
            bool opens = true;
            size_t openings = 0;
            size_t restores = 0;
            uint64_t version = 0;
        };
        const auto mount_disclosure = [&](std::string label, Disclosure& state,
                                          bool eligible = true) {
            AgentNodeDescriptor descriptor;
            descriptor.template_id = 1100;
            descriptor.structural_slot_id = 1;
            descriptor.component_kind = "Accordion";
            descriptor.label = std::move(label);
            descriptor.policy_kind = AgentPolicy::Allow;
            if (eligible) descriptor.agent_flags = FLAG_REVEALS_CHILDREN;
            MacOsAgentMount binding;
            binding.descriptor = std::move(descriptor);
            binding.read = [&state] {
                MacOsAgentState result;
                result.is_open = state.open;
                result.version = state.version;
                return result;
            };
            binding.disclose = [&state](const MacOsAgentInvocation& invocation) {
                check(invocation.reveal && invocation.action == "reveal");
                ++state.openings;
                if (state.opens) {
                    state.open = true;
                    ++state.version;
                }
                return [&state] {
                    ++state.restores;
                    if (state.open) {
                        state.open = false;
                        ++state.version;
                    }
                };
            };
            return bridge.mount(std::move(binding));
        };

        Disclosure first{};
        const auto first_disclosure = mount_disclosure("Advanced", first);
        AgentNodeDescriptor volume = guarded;
        volume.template_id = 1101;
        volume.structural_slot_id = 2;
        volume.label = "Volume";
        volume.section_chain = {"Advanced"};
        volume.policy_kind = AgentPolicy::Allow;
        volume.confirmation_prompt.clear();
        Field volume_field{.state = {.value = text_value("0")}};
        const auto volume_handle = mount_field(volume, volume_field, first_disclosure);
        size_t reveal_approvals = 0;
        size_t action_approvals = 0;
        auto action_decision = MacOsAgentDecision::Allow;
        bool close_on_action = false;
        bridge.set_options({
            .confirm = [&](std::string_view, const MacOsAgentInvocation& invocation) {
                if (invocation.reveal) {
                    ++reveal_approvals;
                    return MacOsAgentDecision::Allow;
                }
                ++action_approvals;
                if (close_on_action) {
                    first.open = false;
                    ++first.version;
                }
                return action_decision;
            },
        });

        JsonReply revealed(bridge.act(set_request(exact_ref(volume_handle), "6")));
        check(revealed.at("ok").flag() && first.open && volume_field.writes == 1);
        check(reveal_approvals == 1 && action_approvals == 0);
        const auto& reveals = revealed.at("reveals").items();
        check(reveals.size() == 1 &&
                  reveals[0].at("index").number<size_t>() == 0 &&
                  reveals[0].at("section_chain").items()[0].text() == "Advanced");

        JsonReply already_open(bridge.act(set_request(exact_ref(volume_handle), "7")));
        check(already_open.at("ok").flag() && volume_field.writes == 2);
        check(reveal_approvals == 1 && already_open.at("reveals").items().empty());

        first.open = false;
        ++first.version;
        AgentNodeDescriptor confirmed = volume;
        confirmed.template_id = 1102;
        confirmed.structural_slot_id = 3;
        confirmed.label = "Confirmed volume";
        confirmed.policy_kind = AgentPolicy::Confirm;
        confirmed.confirmation_prompt = "Apply volume?";
        Field confirmed_field{.state = {.value = text_value("1")}};
        const auto confirmed_handle = mount_field(confirmed, confirmed_field, first_disclosure);
        action_decision = MacOsAgentDecision::Deny;
        JsonReply rejected(bridge.act(set_request(exact_ref(confirmed_handle), "8")));
        check(rejected.code() == "approval_denied" && !first.open &&
                  confirmed_field.writes == 0 && first.restores == 1);
        check(reveal_approvals == 2 && action_approvals == 1);
        check(rejected.at("reveals").items().empty());

        action_decision = MacOsAgentDecision::Allow;
        close_on_action = true;
        AgentNodeDescriptor drifting = confirmed;
        drifting.template_id = 1105;
        drifting.structural_slot_id = 6;
        drifting.label = "Drifting volume";
        Field drifting_field{.state = {.value = text_value("2")}};
        const auto drifting_handle = mount_field(drifting, drifting_field, first_disclosure);
        JsonReply drifted_closed(bridge.act(set_request(exact_ref(drifting_handle), "11")));
        check(drifted_closed.code() == "validation_failed" &&
                  !first.open && drifting_field.writes == 0 && first.restores == 2);

        Disclosure broken{};
        broken.opens = false;
        const auto broken_disclosure = mount_disclosure("Broken disclosure", broken);
        AgentNodeDescriptor broken_child = volume;
        broken_child.template_id = 1103;
        broken_child.structural_slot_id = 4;
        broken_child.label = "Broken child";
        broken_child.section_chain = {"Broken disclosure"};
        Field broken_field{.state = {.value = text_value("0")}};
        const auto broken_handle = mount_field(broken_child, broken_field, broken_disclosure);
        JsonReply still_closed(bridge.act(set_request(exact_ref(broken_handle), "9")));
        check(still_closed.code() == "validation_failed" &&
                  broken_field.writes == 0 && !broken.open && broken.restores == 1);

        Disclosure ineligible{};
        const auto ineligible_disclosure =
            mount_disclosure("Ineligible disclosure", ineligible, false);
        AgentNodeDescriptor blocked = volume;
        blocked.template_id = 1104;
        blocked.structural_slot_id = 5;
        blocked.label = "Blocked child";
        blocked.section_chain = {"Ineligible disclosure"};
        Field blocked_field{.state = {.value = text_value("0")}};
        const auto blocked_handle = mount_field(blocked, blocked_field, ineligible_disclosure);
        JsonReply blocked_reply(bridge.act(set_request(exact_ref(blocked_handle), "10")));
        check(blocked_reply.code() == "target_not_found" &&
                  blocked_field.writes == 0 && !ineligible.open);
    }
}

void test_agent_human_editing_rechecks() {
    @autoreleasepool {
        MacOsNativeHost host;
        MacOsAgentBridge bridge(&host);
        bool open = false;
        size_t openings = 0;
        size_t restores = 0;
        size_t writes = 0;
        std::function<void()> after_target_read;

        AgentNodeDescriptor section;
        section.template_id = 200;
        section.structural_slot_id = 1;
        section.component_kind = "Accordion";
        section.label = "Advanced";
        section.policy_kind = AgentPolicy::Allow;
        section.agent_flags = FLAG_REVEALS_CHILDREN;
        const auto disclosure = bridge.mount({
            .descriptor = section,
            .read = [&] {
                return MacOsAgentState{.is_open = open};
            },
            .disclose = [&](const MacOsAgentInvocation& step) -> std::function<void()> {
                check(step.reveal && step.action == "reveal");
                open = true;
                ++openings;
                return [&] {
                    open = false;
                    ++restores;
                };
            },
        });

        AgentNodeDescriptor control;
        control.template_id = 201;
        control.structural_slot_id = 2;
        control.component_kind = "input";
        control.label = "Agent value";
        control.section_chain = {"Advanced"};
        control.policy_kind = AgentPolicy::Allow;
        control.value_domain.kind = AgentDomainKind::Text;
        control.actions.push_back({"set_value", kNoIndex, {CodecId::GermanString24}});
        const auto target = bridge.mount({
            .descriptor = control,
            .parent = disclosure,
            .read = [&] {
                if (after_target_read) {
                    auto callback = std::move(after_target_read);
                    after_target_read = {};
                    callback();
                }
                return MacOsAgentState{.value = text_value("initial")};
            },
            .dispatch = [&](const MacOsAgentInvocation&) {
                ++writes;
                return MacOsAgentDispatch{true, {}};
            },
        });
        const std::string set =
            "{\"steps\":[{\"ref\":\"c" + std::to_string(target.generation) +
            "\",\"action\":\"set_value\",\"args\":[\"next\"]}]}";

        bridge.set_options({
            .confirm = [&](std::string_view, const MacOsAgentInvocation& step) {
                check(step.reveal);
                host.set_human_editing(true);
                return MacOsAgentDecision::Allow;
            },
        });
        check(JsonReply(bridge.act(set)).code() == "human_editing");
        check(!open && openings == 0 && restores == 0 && writes == 0);
        host.end_human_editing();

        bridge.set_options({
            .confirm = [](std::string_view, const MacOsAgentInvocation& step) {
                check(step.reveal);
                return MacOsAgentDecision::Allow;
            },
        });
        after_target_read = [&] { host.set_human_editing(true); };
        check(JsonReply(bridge.act(set)).code() == "human_editing");
        check(!open && openings == 1 && restores == 1 && writes == 0);
        host.end_human_editing();
    }
}

void test_agent_closed_query_authorization() {
    @autoreleasepool {
        struct Panel {
            bool open = false;
            size_t openings = 0;
            size_t restores = 0;
        };
        const auto mount_panel = [](MacOsAgentBridge& owner, std::string label, Panel& state,
                                    std::optional<MacOsAgentHandle> parent = std::nullopt) {
            AgentNodeDescriptor panel_descriptor;
            panel_descriptor.template_id = 400;
            panel_descriptor.structural_slot_id = 1;
            panel_descriptor.component_kind = "Accordion";
            panel_descriptor.label = std::move(label);
            panel_descriptor.policy_kind = AgentPolicy::Allow;
            panel_descriptor.agent_flags = FLAG_REVEALS_CHILDREN;
            return owner.mount({
                .descriptor = std::move(panel_descriptor),
                .parent = parent,
                .read = [&] { return MacOsAgentState{.is_open = state.open}; },
                .disclose = [&](const MacOsAgentInvocation& step) -> std::function<void()> {
                    check(step.reveal && !state.open);
                    state.open = true;
                    ++state.openings;
                    return [&] {
                        state.open = false;
                        ++state.restores;
                    };
                },
            });
        };
        const auto mount_row = [](MacOsAgentBridge& owner, std::string label,
                                  MacOsAgentHandle parent) {
            AgentNodeDescriptor row;
            row.template_id = 401;
            row.structural_slot_id = 3;
            row.component_kind = "input";
            row.label = std::move(label);
            row.policy_kind = AgentPolicy::Allow;
            row.value_domain.kind = AgentDomainKind::Text;
            row.actions.push_back({"set_value", kNoIndex, {CodecId::GermanString24}});
            return owner.mount({
                .descriptor = std::move(row),
                .parent = parent,
                .read = [] { return MacOsAgentState{.value = text_value("row")}; },
            });
        };

        MacOsNativeHost host;
        MacOsAgentBridge bridge(&host);
        Panel outer;
        Panel inner;
        const auto outer_handle = mount_panel(bridge, "Outer", outer);
        const auto inner_handle = mount_panel(bridge, "Inner", inner, outer_handle);
        mount_row(bridge, "Deep value", inner_handle);

        size_t approvals = 0;
        bridge.set_options({
            .confirm = [&](std::string_view, const MacOsAgentInvocation& step) {
                check(step.reveal);
                ++approvals;
                return MacOsAgentDecision::Allow;
            },
        });
        JsonReply plain(bridge.query(R"({"text":"Deep value"})"));
        check(plain.at("entries").items().empty());
        check(approvals == 0 && !outer.open && !inner.open &&
              outer.openings == 0 && inner.openings == 0);

        JsonReply closed(bridge.query(R"({"text":"Deep value","closed":true})"));
        const auto& entries = closed.at("entries").items();
        check(entries.size() == 1 && entries.front().at("label").text() == "Deep value");
        check(approvals == 2 && !outer.open && !inner.open &&
              outer.openings == 1 && inner.openings == 1 &&
              outer.restores == 1 && inner.restores == 1);

        size_t denied = 0;
        bridge.set_options({
            .confirm = [&](std::string_view, const MacOsAgentInvocation& step) {
                check(step.reveal);
                ++denied;
                return MacOsAgentDecision::Deny;
            },
        });
        JsonReply rejected(bridge.query(R"({"text":"Deep value","closed":true})"));
        check(rejected.at("code").text() == "approval_denied");
        check(denied == 1 && !outer.open && !inner.open &&
              outer.restores == 1 && inner.restores == 1);

        MacOsAgentBridge sampling(&host);
        Panel rows;
        const auto rows_handle = mount_panel(sampling, "Rows", rows);
        for (int index = 1; index <= 4; ++index) {
            mount_row(sampling, "Row " + std::to_string(index), rows_handle);
        }
        size_t sampling_approvals = 0;
        sampling.set_options({
            .confirm = [&](std::string_view, const MacOsAgentInvocation& step) {
                check(step.reveal);
                ++sampling_approvals;
                return MacOsAgentDecision::Allow;
            },
        });
        JsonReply sampled(sampling.query(R"({"closed":true})"));
        check(sampled.at("entries").items().size() == 4);
        check(sampled.at("entries").source.find("Row 4") == std::string_view::npos);
        check(sampling_approvals == 1 && !rows.open &&
              rows.openings == 1 && rows.restores == 1);

        MacOsAgentBridge limited(&host);
        std::vector<Panel> panels(25);
        for (size_t index = 0; index < panels.size(); ++index) {
            const auto panel = mount_panel(
                limited, "Panel " + std::to_string(index), panels[index]);
            mount_row(limited, "Child " + std::to_string(index), panel);
        }
        size_t limit_approvals = 0;
        limited.set_options({
            .confirm = [&](std::string_view, const MacOsAgentInvocation& step) {
                check(step.reveal);
                ++limit_approvals;
                return MacOsAgentDecision::Allow;
            },
        });
        JsonReply bounded(limited.query(R"({"closed":true})"));
        check(bounded.at("entries").items().size() == 49);
        check(bounded.at("entries").source.find("Child 24") == std::string_view::npos);
        size_t openings = 0;
        size_t restores = 0;
        for (const auto& panel : panels) {
            openings += panel.openings;
            restores += panel.restores;
            check(!panel.open);
        }
        check(limit_approvals == 24 && openings == 24 && restores == 24 &&
              panels.back().openings == 0);
    }
}

void test_agent_closed_integer_domain() {
    @autoreleasepool {
        MacOsNativeHost host;
        MacOsAgentBridge bridge(&host);
        struct Field {
            CodecId codec = CodecId::I64;
            uint64_t bits = 0;
            size_t writes = 0;
        };
        const auto mount_field = [&](Field& field, CodecId codec, int64_t option,
                                     uint64_t initial, std::string label) {
            AgentNodeDescriptor control;
            control.template_id = 500;
            control.structural_slot_id = 5;
            control.component_kind = "input";
            control.label = std::move(label);
            control.policy_kind = AgentPolicy::Allow;
            control.value_domain.kind = AgentDomainKind::ClosedItems;
            control.value_domain.items.push_back(AgentItem{option, "Only"});
            control.actions.push_back({"set_value", kNoIndex, {codec}});
            field.codec = codec;
            field.bits = initial;
            return bridge.mount({
                .descriptor = std::move(control),
                .read = [&field] {
                    return MacOsAgentState{.value = Literal{field.codec, field.bits, {}}};
                },
                .dispatch = [&field](const MacOsAgentInvocation& step) {
                    field.bits = step.args.front().bits;
                    ++field.writes;
                    return MacOsAgentDispatch{true, {}};
                },
            });
        };
        const auto set_request = [](MacOsAgentHandle handle, std::string_view value) {
            return "{\"steps\":[{\"ref\":\"c" + std::to_string(handle.generation) +
                "\",\"action\":\"set_value\",\"args\":[\"" + std::string(value) + "\"]}]}";
        };

        Field signed_field;
        constexpr uint64_t signed_option = uint64_t{9007199254740993ULL};
        const auto signed_handle = mount_field(
            signed_field, CodecId::I64, int64_t{9007199254740993LL},
            signed_option, "Signed integer");
        check(JsonReply(bridge.act(set_request(signed_handle, "9007199254740992"))).code() ==
                  "invalid_structure" &&
              signed_field.writes == 0);
        check(JsonReply(bridge.act(set_request(signed_handle, "9007199254740993")))
                  .at("ok").flag());
        check(signed_field.writes == 1 && signed_field.bits == signed_option);

        Field unsigned_field;
        constexpr uint64_t unsigned_option = 9223372036854775807ULL;
        const auto unsigned_handle = mount_field(
            unsigned_field, CodecId::U64, std::numeric_limits<int64_t>::max(),
            unsigned_option, "Unsigned integer");
        check(JsonReply(bridge.act(set_request(unsigned_handle, "9223372036854775806"))).code() ==
                  "invalid_structure" &&
              unsigned_field.writes == 0);
        check(JsonReply(bridge.act(set_request(unsigned_handle, "9223372036854775807")))
                  .at("ok").flag());
        check(unsigned_field.writes == 1 && unsigned_field.bits == unsigned_option);
    }
}

void test_agent_dispatch_generation_recheck() {
    @autoreleasepool {
        MacOsNativeHost host;
        MacOsAgentBridge bridge(&host);
        MacOsAgentHandle target{};
        bool open = false;
        bool retire_after_open = false;
        size_t opened_reads = 0;
        size_t openings = 0;
        size_t restores = 0;
        size_t writes = 0;

        AgentNodeDescriptor section;
        section.template_id = 300;
        section.structural_slot_id = 1;
        section.component_kind = "Accordion";
        section.label = "Advanced";
        section.policy_kind = AgentPolicy::Allow;
        section.agent_flags = FLAG_REVEALS_CHILDREN;
        const auto disclosure = bridge.mount({
            .descriptor = section,
            .read = [&] {
                if (open && retire_after_open && ++opened_reads == 2) {
                    check(bridge.unmount(target));
                }
                return MacOsAgentState{.is_open = open};
            },
            .disclose = [&](const MacOsAgentInvocation& step) -> std::function<void()> {
                check(step.reveal);
                open = true;
                ++openings;
                return [&] {
                    open = false;
                    ++restores;
                };
            },
        });

        AgentNodeDescriptor control;
        control.template_id = 301;
        control.structural_slot_id = 2;
        control.component_kind = "input";
        control.label = "Agent value";
        control.section_chain = {"Advanced"};
        control.policy_kind = AgentPolicy::Allow;
        control.value_domain.kind = AgentDomainKind::Text;
        control.actions.push_back({"set_value", kNoIndex, {CodecId::GermanString24}});
        target = bridge.mount({
            .descriptor = control,
            .parent = disclosure,
            .read = [] { return MacOsAgentState{.value = text_value("initial")}; },
            .dispatch = [&](const MacOsAgentInvocation&) {
                ++writes;
                return MacOsAgentDispatch{true, {}};
            },
        });
        bridge.set_options({
            .confirm = [](std::string_view, const MacOsAgentInvocation& step) {
                check(step.reveal);
                return MacOsAgentDecision::Allow;
            },
        });
        const std::string set =
            "{\"steps\":[{\"ref\":\"c" + std::to_string(target.generation) +
            "\",\"action\":\"set_value\",\"args\":[\"next\"]}]}";
        retire_after_open = true;
        check(JsonReply(bridge.act(set)).code() == "stale_ref");
        check(!open && openings == 1 && restores == 1 && writes == 0);
    }
}

} // namespace

void test_native_rich_text_spans() {
    SimWindow sim({240, 80});
    NodeSpec root_spec;
    root_spec.style.width = 240;
    root_spec.style.height = 80;
    root_spec.style.paint.bg = 0xffffffff;
    const auto root = sim.create_node(kNoNode, root_spec);

    NodeSpec label_spec{.primitive = PrimitiveKind::Text, .role = Role::Text, .text = "fn 你好()"};
    label_spec.style.width = 200;
    label_spec.style.height = 36;
    label_spec.style.font_size = 20;
    label_spec.style.paint.color = 0x172033ff;
    const auto label = sim.create_node(root, label_spec);

    MacOsNativeHost host({.width = 240, .height = 80});
    host.apply(sim.commit());

    const std::array<TextSpanRun, 2> spans{{
        {0, 2, 0xe11d48ff, 0, 0},
        {3, 9, 0x1d4ed8ff, 0xfef08aff, 1},
    }};
    sim.set_text_spans(label, spans);
    host.apply(sim.commit());

    auto* view = (__bridge NSView*)host.native_view_of(label);
    check(view != nil);
    NSBitmapImageRep* bitmap = [view bitmapImageRepForCachingDisplayInRect:view.bounds];
    check(bitmap != nil);
    [view cacheDisplayInRect:view.bounds toBitmapImageRep:bitmap];
    bool saw_yellow_bg = false;
    for (NSInteger y = 0; y < bitmap.pixelsHigh && !saw_yellow_bg; ++y) {
        for (NSInteger x = 0; x < bitmap.pixelsWide; ++x) {
            NSColor* c = [[bitmap colorAtX:x y:y] colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
            if (c && c.redComponent > 0.85 && c.greenComponent > 0.80 && c.blueComponent < 0.65 && c.alphaComponent > 0.5) {
                saw_yellow_bg = true;
                break;
            }
        }
    }
    check(saw_yellow_bg, "expected CoreText span background highlight pixels on macOS");
}

void test_native_virtual_accessibility() {
    MacOsNativeHost host;
    SimWindow sim({160, 90});
    const auto root = sim.create_node(kNoNode, {});
    NodeSpec scroll_spec{.primitive = Scroll};
    scroll_spec.style.height = 40;
    const auto scroll = sim.create_node(root, scroll_spec);
    NodeSpec canvas_spec{.primitive = Canvas};
    canvas_spec.style.height = 120;
    size_t calls = 0;
    canvas_spec.virtual_accessibility = [&] {
        ++calls;
        return std::vector<VirtualAccessNode>{{.stable_key = "heading", .role = Role::Heading,
            .label = "Introduction", .value = "Version 2", .metadata = {3, "Chapter"},
            .bounds_in_surface = {8, 15, 80, 12}}};
    };
    const auto canvas = sim.create_node(scroll, std::move(canvas_spec));
    host.apply(sim.commit());
    sim.scroll_node(scroll, 0, 20);
    host.apply(sim.last_batch());
    check(!sim.assistive_tech_active() && calls == 0);
    NSView* view = (__bridge NSView*)host.native_view_of(canvas);
    auto* element = (NSAccessibilityElement*)view.accessibilityChildren.lastObject;
    check([element isKindOfClass:NSAccessibilityElement.class]);
    check([element.accessibilityRole isEqualToString:@"AXHeading"]);
    check([element.accessibilityLabel isEqualToString:@"Introduction"]);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    check([[element accessibilityAttributeValue:@"AXHeadingLevel"] isEqual:@3]);
#pragma clang diagnostic pop
    check([element.accessibilityValue isEqualToString:@"Version 2"]);
    check([element.accessibilityRoleDescription isEqualToString:@"Chapter"]);
    check(sim.assistive_tech_active() && calls == 1);
    check(view.accessibilityChildren.lastObject == element);
    MacOsAgentBridge agent(&host);
    const auto tree = agent.accessibility_tree_json();
    check(tree.find("\"heading_level\":3,\"role_description\":\"Chapter\"") != std::string::npos);
    check(tree.find("\"bounds\":{\"x\":8,\"y\":0,\"w\":80,\"h\":7},\"children\":[]") != std::string::npos);
    sim.set_assistive_tech_active(false);
    sim.scroll_node(scroll, 0, 20);
    host.apply(sim.last_batch());
    check(calls == 3 && !sim.assistive_tech_active());
    check(view.accessibilityChildren.count == 0 && sim.assistive_tech_active());
}

int main() {
    @autoreleasepool {
        test_input_rebinding();
        test_native_transfer();
        std::cout << "PASS native multi-MIME clipboard\n";
        test_native_paint_order();
        std::cout << "PASS native CSS paint order\n";
        test_native_virtual_accessibility();
        test_native_mount_and_parity();
        std::cout << "PASS native mount and layout/accessibility parity\n";
        test_core_text_cache();
        test_native_rich_text_spans();
        std::cout << "PASS CoreText TextSpanRun rich-text rendering\n";
        std::cout << "PASS CoreText measurement and cache\n";
        test_dirty_updates_and_teardown();
        std::cout << "PASS dirty updates, keyed reorder, and teardown\n";
        test_spring_120hz();
        std::cout << "PASS 120 Hz spring animation\n";
        test_non_activating_confirmation_preserves_focus();
        std::cout << "PASS non-activating confirmation preserves focus\n";
        test_ime_and_selection_survive_agent_updates();
        std::cout << "PASS IME and selection survive agent updates\n";
        test_custom_text_input();
        std::cout << "PASS custom text input protocol\n";
        test_agent_settings_fixture_parity();
        std::cout << "PASS Settings fixture snapshot parity\n";
        test_agent_actions_policies_and_generations();
        std::cout << "PASS agent policies, confirmations, and generations\n";
        test_agent_expect_authorization_and_disclosures();
        std::cout << "PASS agent assertion authorization and disclosures\n";
        test_agent_human_editing_rechecks();
        std::cout << "PASS agent human-editing rechecks\n";
        test_agent_closed_query_authorization();
        std::cout << "PASS agent closed-query authorization and limits\n";
        test_agent_closed_integer_domain();
        std::cout << "PASS agent exact closed integer domains\n";
        test_agent_dispatch_generation_recheck();
        std::cout << "PASS agent dispatch generation recheck\n";
        std::cout << "16/16 macOS native host contracts passed\n";
    }
}
