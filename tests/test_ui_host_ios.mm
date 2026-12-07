#include "kova/common/json.hpp"
#include "kova/ui_host/ios_host.hpp"

#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <limits>
#include <source_location>

namespace {

using namespace kova::ui;
using namespace kova::ui_host;
using namespace kova::view_backend;
using kova::common::Json;
using kova::common::JsonReader;

void check(bool condition, std::source_location at = std::source_location::current()) {
    if (!condition) throw std::runtime_error("line " + std::to_string(at.line()));
}

struct Batch {
    FrameArena arena;

    void create(NodeId id, NodeId parent, PrimitiveKind kind, Role role, std::string_view name) {
        KovaMountOp op{.opcode = KOVA_MOUNT_CREATE_NODE, .node_id = id};
        op.payload.create = {{parent, 0}, 0, static_cast<uint8_t>(kind), static_cast<uint8_t>(role),
                             0, 0, arena.copy_string(name)};
        arena.push(op);
    }

    void bounds(NodeId id, kova::ui::Rect rect) {
        KovaMountOp op{.opcode = KOVA_MOUNT_SET_BOUNDS, .node_id = id};
        op.payload.bounds = {rect, 1};
        arena.push(op);
    }

    void text(NodeId id, std::string_view text) {
        KovaMountOp op{.opcode = KOVA_MOUNT_SET_TEXT, .node_id = id};
        op.payload.text = {arena.copy_string(text), apple_common::tabular_nums, 18};
        arena.push(op);
    }

    void composite(NodeId id, Composite value) {
        KovaMountOp op{.opcode = KOVA_MOUNT_SET_COMPOSITE, .node_id = id};
        op.payload.composite = value;
        arena.push(op);
    }

    void apply(IosNativeHost& host) { host.apply(arena.seal()); }
};

void test_mount(IosNativeHost& host) {
    Batch batch;
    batch.create(1, 0, PrimitiveKind::Scroll, Role::List, "Results");
    batch.bounds(1, {10, 15, 240, 100});
    batch.create(2, 1, PrimitiveKind::Text, Role::Heading, "Totals");
    batch.bounds(2, {0, 0, 210, 48});
    batch.text(2, "office Café 漢字");
    batch.create(3, 1, PrimitiveKind::Overlay, Role::Dialog, "Help");
    batch.bounds(3, {0, 0, 25, 25});
    batch.create(4, 1, PrimitiveKind::View, Role::ListItem, "Report");
    batch.bounds(4, {0, 280, 300, 60});
    batch.composite(1, {1, 0, 0, 1, 0, 0, 1, 8, 42});
    KovaMountOp paint{.opcode = KOVA_MOUNT_SET_PAINT, .node_id = 4};
    paint.payload.paint = {.bg = 0xff0000ff, .radius = 12};
    batch.arena.push(paint);
    batch.apply(host);

    UIScrollView* scroll = (UIScrollView*)host.hatch<UIView>(1);
    check([scroll isKindOfClass:UIScrollView.class]);
    check(CGSizeEqualToSize(scroll.contentSize, CGSizeMake(300, 340)));
    check(CGPointEqualToPoint(scroll.contentOffset, CGPointMake(8, 42)));
    check([scroll.subviews indexOfObject:host.hatch<UIView>(3)] >
          [scroll.subviews indexOfObject:host.hatch<UIView>(4)]);
    check(host.hatch<CALayer>(4).cornerRadius == 12);
    check([host.hatch<CALayer>(4).cornerCurve isEqualToString:kCACornerCurveContinuous]);
    check(host.hatch<CALayer>(4).borderWidth == 1);
    check((host.hatch<UIView>(2).accessibilityTraits & UIAccessibilityTraitHeader) != 0);
    check(host.bounds_of(4) == kova::ui::Rect{0, 280, 300, 60});
    check(host.text_of(2) == "office Café 漢字");

    auto tree = host.accessibility_tree_json();
    const auto json = JsonReader(tree).read();
    const auto& list = json.at("children").items().front();
    check(list.at("role").text() == "AXList" && list.at("label").text() == "Results");
    check(list.at("children").items()[1].at("label").text() == "Help");

    scroll.contentOffset = CGPointMake(13, 52);
    const UIView* row = host.hatch<UIView>(4);
    KovaMountOp move{.opcode = KOVA_MOUNT_MOVE_NODE, .node_id = 4};
    move.payload.move = {1, 2};
    batch.arena.push(move);
    batch.bounds(4, {0, 290, 300, 60});
    batch.apply(host);
    check(host.hatch<UIView>(4) == row);
    check(CGPointEqualToPoint(scroll.contentOffset, CGPointMake(13, 52)));
    check(CGSizeEqualToSize(scroll.contentSize, CGSizeMake(300, 350)));
    check([scroll.subviews indexOfObject:host.hatch<UIView>(2)] >
          [scroll.subviews indexOfObject:host.hatch<UIView>(4)]);

    constexpr auto unbounded = std::numeric_limits<float>::infinity();
    auto a = IosNativeHost::measure_text("1111", apple_common::tabular_nums, 18, unbounded);
    auto b = IosNativeHost::measure_text("8888", apple_common::tabular_nums, 18, unbounded);
    check(a.w == b.w && a.h == b.h && a.w > 0 && a.lines == 1);
    check(IosNativeHost::measure_text("office Café 漢字", 0, 18, 65).lines > 1);
    UIView* text = host.hatch<UIView>(2);
    auto renderer = [[UIGraphicsImageRenderer alloc] initWithSize:text.bounds.size];
    UIImage* rendered = [renderer imageWithActions:^(UIGraphicsImageRendererContext* context) {
        [text.layer renderInContext:context.CGContext];
    }];
    auto pixels = CGDataProviderCopyData(CGImageGetDataProvider(rendered.CGImage));
    std::span bytes(CFDataGetBytePtr(pixels), static_cast<size_t>(CFDataGetLength(pixels)));
    check(std::ranges::any_of(bytes, [](uint8_t value) { return value != 0; }));
    std::vector<uint8_t> plain_pixels(bytes.begin(), bytes.end());
    CFRelease(pixels);

    const std::array<TextSpanRun, 2> spans{{
        {0, 6, 0xe11d48ff, 0xfef08aff, 1},
        {7, 12, 0x2563ebff, 0, 0},
    }};
    KovaMountOp span_op{.opcode = KOVA_MOUNT_SET_TEXT_SPANS, .node_id = 2};
    span_op.payload.text_spans = batch.arena.copy_text_spans(spans);
    batch.arena.push(span_op);
    batch.apply(host);
    UIImage* styled = [renderer imageWithActions:^(UIGraphicsImageRendererContext* context) {
        [text.layer renderInContext:context.CGContext];
    }];
    auto styled_data = CGDataProviderCopyData(CGImageGetDataProvider(styled.CGImage));
    std::span styled_bytes(CFDataGetBytePtr(styled_data), static_cast<size_t>(CFDataGetLength(styled_data)));
    check(!std::ranges::equal(plain_pixels, styled_bytes));
    CFRelease(styled_data);

    batch.arena.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 1});
    batch.apply(host);
    check(host.node_count() == 0 && scroll.superview == nil);
}

void test_image_surface_and_spring(IosNativeHost& host) {
    Batch batch;
    batch.create(1, 0, PrimitiveKind::Image, Role::Image, "Preview");
    batch.create(2, 0, PrimitiveKind::Canvas, Role::None, "");
    batch.bounds(1, {0, 0, 8, 8});
    batch.bounds(2, {0, 10, 32, 32});
    batch.apply(host);

    auto encoder = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(2, 2)];
    NSData* png = [encoder PNGDataWithActions:^(UIGraphicsImageRendererContext* context) {
        [UIColor.redColor setFill];
        [context fillRect:CGRectMake(0, 0, 2, 2)];
    }];
    check(host.set_image(1, {static_cast<const std::byte*>(png.bytes), png.length}));
    UIImageView* image = (UIImageView*)host.hatch<UIView>(1);
    UIImage* previous = image.image;
    const std::byte invalid[]{std::byte{0xAA}};
    check(previous && !host.set_image(1, invalid) && image.image == previous);

    NSDictionary* properties = @{
        (__bridge NSString*)kIOSurfaceWidth : @32,
        (__bridge NSString*)kIOSurfaceHeight : @32,
        (__bridge NSString*)kIOSurfaceBytesPerElement : @4,
        (__bridge NSString*)kIOSurfacePixelFormat : @(0x42475241), // BGRA
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    check(surface != nullptr);
    host.set_gpu_surface(2, surface, 2);
    CALayer* layer = host.hatch<CALayer>(2);
    check(layer.contents == (__bridge id)surface && layer.contentsScale == 2);
    const auto surface_id = IOSurfaceGetID(surface);
    CFRelease(surface);
    id backing = layer.contents;
    check(backing && IOSurfaceGetID((__bridge IOSurfaceRef)backing) == surface_id);
    [layer setNeedsDisplay];
    [layer displayIfNeeded];
    check(layer.contents == backing);
    host.set_gpu_surface(2, nullptr);
    check(layer.contents == nil);

    host.set_spring(2, 24);
    batch.composite(2, {1, 0, 0, 1, 80, 0, 0.5f, 0, 0});
    batch.apply(host);
    check(layer.affineTransform.tx == 0 && layer.opacity == 1);
    check(host.step_animations(1.0 / 120) && layer.affineTransform.tx > 0 &&
          layer.affineTransform.tx < 80);
    for (int tick = 0; tick < 240 && host.step_animations(1.0 / 120); ++tick) {}
    check(layer.affineTransform.tx == 80 && layer.opacity == 0.5f);
    batch.arena.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 1});
    batch.arena.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 2});
    batch.apply(host);
}

void test_navigation_and_sheet(IosNativeHost& host) {
    check(host.navigation_bar() == host.hatch<UINavigationController>().navigationBar);
    check([host.navigation_bar().topItem.title isEqualToString:@"Kova Tests"]);
    auto tab_bar = host.tab_bar();
    tab_bar.items = @[[[UITabBarItem alloc] initWithTabBarSystemItem:UITabBarSystemItemFavorites tag:1]];
    tab_bar.selectedItem = tab_bar.items.firstObject;
    [host.navigation_controller().view layoutIfNeeded];
    check(tab_bar == host.tab_bar() && tab_bar.superview != nil && tab_bar.selectedItem.tag == 1);
    check(tab_bar.frame.size.height > 0 &&
          CGRectGetMaxY(host.native_view().frame) == CGRectGetMinY(tab_bar.frame));
    auto sheet_content = [UIViewController new];
    check(host.present_sheet(sheet_content, {.medium_detent = true, .shows_grabber = true}, false));
    check(host.native_sheet() == sheet_content.sheetPresentationController);
    check(host.native_sheet().detents.count == 2 && host.native_sheet().prefersGrabberVisible);
    check(!host.present_sheet([UIViewController new], {}, false));
    [sheet_content loadViewIfNeeded];
    [host.navigation_controller().view layoutIfNeeded];
    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    unsigned resolutions = 0;
    bool approved = true;
    check(host.present_confirmation("Approve sheet action", [&](bool allowed) {
        ++resolutions;
        approved = allowed;
    }));
    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    check(host.confirmation_prompt() == "Approve sheet action");
    host.dismiss_sheet(false);
    check(host.native_sheet() == nil);
    check(resolutions == 1 && !approved && !host.confirmation_visible());
    check(host.confirmation_prompt().empty());
    host.dismiss_confirmation();
    check(resolutions == 1);
    host.haptic(IosHaptic::Light);
    host.haptic(IosHaptic::Success);
    host.haptic(IosHaptic::Selection);
}

void test_editing(IosNativeHost& host) {
    Batch batch;
    batch.create(1, 0, PrimitiveKind::Input, Role::TextBox, "Single line");
    batch.create(2, 0, PrimitiveKind::Input, Role::TextBox, "Multiple lines");
    batch.bounds(1, {0, 0, 200, 36});
    batch.bounds(2, {0, 36, 200, 90});
    batch.text(1, "initial");
    batch.text(2, "initial");
    batch.apply(host);
    check([host.hatch<UIView>(1) isKindOfClass:UITextField.class]);
    check([host.hatch<UIView>(2) isKindOfClass:UITextView.class]);

    for (NodeId node : {1, 2}) {
        UIView<UITextInput>* view = (UIView<UITextInput>*)host.hatch<UIView>(node);
        check([view becomeFirstResponder] && host.focused_editing_node() == node);
        [view setMarkedText:@"漢字" selectedRange:NSMakeRange(1, 0)];
        check(view.markedTextRange != nil && host.has_marked_text() && host.is_human_editing());
        const auto composed = host.text_of(node);
        const auto offset = [view offsetFromPosition:view.beginningOfDocument
                                          toPosition:view.selectedTextRange.start];
        batch.text(node, "first agent update");
        batch.text(node, "last agent update");
        batch.apply(host);
        check(host.text_of(node) == composed && host.deferred_text_updates() == 1);
        check(host.has_marked_text() && [view offsetFromPosition:view.beginningOfDocument
                                                      toPosition:view.selectedTextRange.start] == offset);
        [view unmarkText];
        host.flush_deferred_text();
        check(host.text_of(node) == composed && host.deferred_text_updates() == 1);
        check([view resignFirstResponder]);
        host.flush_deferred_text();
        check(host.text_of(node) == "last agent update" && host.deferred_text_updates() == 0);
    }

    auto external = [[UITextField alloc] initWithFrame:CGRectMake(0, 120, 100, 34)];
    [host.native_view().superview addSubview:external];
    check([external becomeFirstResponder] && host.is_human_editing() && !host.focused_editing_node());
    [external resignFirstResponder];
    [external removeFromSuperview];

    host.set_human_editing(true);
    batch.text(1, "guarded");
    batch.apply(host);
    check(host.human_editing() && host.deferred_text_updates() == 1);
    batch.arena.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 1});
    batch.arena.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 2});
    batch.apply(host);
    host.end_human_editing();
    check(!host.is_human_editing() && host.deferred_text_updates() == 0);
}

struct Reply {
    explicit Reply(std::string wire) : wire(std::move(wire)), json(JsonReader(this->wire).read()) {}
    std::string code() const { return json.at("failed_step").at("code").text(); }
    std::string wire;
    Json json;
};

std::string request(IosAgentHandle handle, std::string_view action, std::string_view args) {
    return "{\"steps\":[{\"ref\":\"c" + std::to_string(handle.generation) + "\",\"action\":\"" +
           std::string(action) + "\",\"args\":[" + std::string(args) + "]}]}";
}

AgentNodeDescriptor descriptor(uint32_t slot, std::string label, AgentPolicy policy) {
    AgentNodeDescriptor result;
    result.template_id = 42;
    result.structural_slot_id = slot;
    result.component_kind = "input";
    result.label = std::move(label);
    result.value_domain.kind = AgentDomainKind::Text;
    result.actions = {{"set_value", kNoIndex, {CodecId::GermanString24}}};
    result.policy_kind = policy;
    return result;
}

void test_agent_policy_and_confirmation(IosNativeHost& host) {
    check(host.agent_actions_available());
    IosAgentBridge bridge(&host);
    IosAgentState secret{.value = Literal{CodecId::GermanString24, 0, "private-token"}};
    unsigned writes = 0;
    auto binding = [&](uint32_t slot, std::string label, AgentPolicy policy) {
        return IosAgentMount{
            .descriptor = descriptor(slot, std::move(label), policy),
            .read = [&] { return secret; },
            .dispatch = [&](const IosAgentInvocation& step) {
                secret.value = step.args.front();
                ++secret.version;
                ++writes;
                return IosAgentDispatch{true, {}};
            },
        };
    };
    auto hidden = bridge.mount(binding(1, "Hidden value", AgentPolicy::Hidden));
    auto secret_handle = bridge.mount(binding(2, "Clé API", AgentPolicy::Secret));
    auto redact = binding(3, "Redacted token", AgentPolicy::Redact);
    redact.read = [] { return IosAgentState{.value = Literal{CodecId::GermanString24, 0, "billing-value"}}; };
    bridge.mount(std::move(redact));
    auto snapshot = Reply(bridge.snapshot());
    check(snapshot.json.items().size() == 2);
    check(snapshot.wire.find("private-token") == std::string::npos &&
          snapshot.wire.find("billing-value") == std::string::npos);
    const auto filtered = Reply(bridge.query(R"({"text":"CLE"})"));
    const auto& matches = filtered.json.at("entries").items();
    check(matches.size() == 1 && matches.front().at("filled").flag() &&
          matches.front().at("value").text() == "[redacted]");
    const std::string hidden_ref = "c" + std::to_string(hidden.generation);
    const std::string hidden_within =
        bridge.query("{\"within\":\"" + hidden_ref + "\"}");
    const std::string missing_within = bridge.query(R"({"within":"c0"})");
    check(hidden_within == missing_within &&
          JsonReader(hidden_within).read().at("code").text() == "stale_ref");
    const std::string hidden_object_within = bridge.query(
        "{\"within\":{\"idx\":" + std::to_string(hidden.idx) +
        ",\"generation\":" + std::to_string(hidden.generation) + "}}");
    const std::string missing_object_within = bridge.query(
        R"({"within":{"idx":999,"generation":999999}})");
    check(hidden_object_within == missing_object_within &&
          JsonReader(hidden_object_within).read().at("code").text() == "stale_ref");
    check(Reply(bridge.act(request(hidden, "set_value", R"("x")"))).code() == "stale_ref");
    check(Reply(bridge.act(
        "{\"steps\":[{\"ref\":{\"idx\":" + std::to_string(hidden.idx) +
        ",\"generation\":" + std::to_string(hidden.generation) +
        "},\"action\":\"set_value\",\"args\":[\"x\"]}]}")).code() == "stale_ref");
    check(Reply(bridge.act(
        "{\"steps\":[{\"ref\":{\"idx\":999,\"generation\":999999},"
        "\"action\":\"set_value\",\"args\":[\"x\"]}]}")).code() == "stale_ref");
    check(Reply(bridge.act(request(secret_handle, "expect", R"("private-token")"))).code() == "policy_denied");
    const auto update = Reply(bridge.act(request(secret_handle, "set_value", R"("new-token")")));
    check(update.json.at("ok").flag() && update.wire.find("new-token") == std::string::npos && writes == 1);
    check(bridge.unmount(secret_handle) && !bridge.is_live(secret_handle));
    auto reused = bridge.mount(binding(4, "Replacement", AgentPolicy::Secret));
    check(reused.idx == secret_handle.idx && reused.generation != secret_handle.generation);
    check(Reply(bridge.act(request(secret_handle, "set_value", R"("x")"))).code() == "stale_ref");

    auto guarded = binding(5, "Guarded", AgentPolicy::Confirm);
    guarded.descriptor.confirmation_prompt = "Approve this change?";
    guarded.read = [] { return IosAgentState{.value = Literal{CodecId::GermanString24, 0, "initial"}}; };
    auto guarded_handle = bridge.mount(std::move(guarded));
    const auto set = request(guarded_handle, "set_value", R"("next")");
    const auto expect = request(guarded_handle, "expect", R"("initial")");
    check(Reply(bridge.act(expect)).code() == "policy_denied" && !host.confirmation_visible());
    check(Reply(bridge.act(set)).code() == "approval_denied" && writes == 1);
    check(host.confirmation_visible() && host.confirmation_prompt() == "Approve this change?");
    host.dismiss_confirmation();

    unsigned approvals = 0;
    bridge.set_options({
        .confirm = [&](std::string_view prompt, const IosAgentInvocation& step) {
            check(prompt == "Approve this change?" && step.action == "set_value" && !step.reveal);
            ++approvals;
            return IosAgentDecision::Allow;
        },
        .authorize_expect = [&](const IosAgentInvocation& step) { return step.target == guarded_handle; },
    });
    check(Reply(bridge.act(expect)).json.at("ok").flag() && approvals == 0 && writes == 1);
    host.set_human_editing(true);
    check(Reply(bridge.act(set)).code() == "human_editing" && approvals == 0 && writes == 1);
    host.end_human_editing();
    check(Reply(bridge.act(set)).json.at("ok").flag() && approvals == 1 && writes == 2);
}

void test_agent_disclosure_and_numeric_codec(IosNativeHost& host) {
    IosAgentBridge bridge(&host);
    bool open = false;
    int restores = 0;
    float value = 0;
    auto section = descriptor(1, "Advanced", AgentPolicy::Allow);
    section.agent_flags = FLAG_REVEALS_CHILDREN;
    const auto parent = bridge.mount({
        .descriptor = section,
        .read = [&] { return IosAgentState{.is_open = open}; },
        .disclose = [&](const IosAgentInvocation& step) -> std::function<void()> {
            check(step.reveal);
            open = true;
            return [&] { open = false; ++restores; };
        },
    });
    auto control = descriptor(2, "Volume", AgentPolicy::Confirm);
    control.section_chain = {"Advanced"};
    control.value_domain.kind = AgentDomainKind::Number;
    control.value_domain.min = 0;
    control.value_domain.max = 1;
    control.value_domain.step = 0.125;
    control.actions.front().args = {CodecId::F32};
    auto target = bridge.mount({
        .descriptor = control,
        .parent = parent,
        .read = [&] { return IosAgentState{.value = Literal{CodecId::F32, std::bit_cast<uint32_t>(value)}}; },
        .dispatch = [&](const IosAgentInvocation& step) {
            value = std::bit_cast<float>(static_cast<uint32_t>(step.args.front().bits));
            return IosAgentDispatch{true, {}};
        },
    });
    bool allow_write = false;
    bridge.set_options({.confirm = [&](std::string_view, const IosAgentInvocation& step) {
        return step.reveal || allow_write ? IosAgentDecision::Allow : IosAgentDecision::Deny;
    }});
    const auto set = request(target, "set_value", "1.25e-1");
    check(Reply(bridge.act(set)).code() == "approval_denied" && !open && restores == 1 && value == 0);
    allow_write = true;
    const auto result = Reply(bridge.act(set));
    check(result.json.at("ok").flag() && result.json.at("reveals").items().size() == 1 &&
          open && value == 0.125f && result.wire.find("0.125") != std::string::npos);
    check(Reply(bridge.act(request(target, "set_value", "1e-500"))).code() == "invalid_structure");
}

void test_agent_closed_integer_domain(IosNativeHost& host) {
    IosAgentBridge bridge(&host);
    struct Field {
        CodecId codec = CodecId::I64;
        uint64_t bits = 0;
        size_t writes = 0;
    };
    const auto mount_field = [&](Field& field, CodecId codec, int64_t option,
                                 uint64_t initial, std::string label) {
        auto control = descriptor(5, std::move(label), AgentPolicy::Allow);
        control.value_domain.kind = AgentDomainKind::ClosedItems;
        control.value_domain.items.push_back(AgentItem{option, "Only"});
        control.actions.front().args = {codec};
        field.codec = codec;
        field.bits = initial;
        return bridge.mount({
            .descriptor = std::move(control),
            .read = [&field] {
                return IosAgentState{.value = Literal{field.codec, field.bits, {}}};
            },
            .dispatch = [&field](const IosAgentInvocation& step) {
                field.bits = step.args.front().bits;
                ++field.writes;
                return IosAgentDispatch{true, {}};
            },
        });
    };

    Field signed_field;
    constexpr uint64_t signed_option = uint64_t{9007199254740993ULL};
    const auto signed_handle = mount_field(
        signed_field, CodecId::I64, int64_t{9007199254740993LL},
        signed_option, "Signed integer");
    check(Reply(bridge.act(request(signed_handle, "set_value", R"("9007199254740992")")))
              .code() == "invalid_structure" && signed_field.writes == 0);
    check(Reply(bridge.act(request(signed_handle, "set_value", R"("9007199254740993")")))
              .json.at("ok").flag());
    check(signed_field.writes == 1 && signed_field.bits == signed_option);

    Field unsigned_field;
    constexpr uint64_t unsigned_option = 9223372036854775807ULL;
    const auto unsigned_handle = mount_field(
        unsigned_field, CodecId::U64, std::numeric_limits<int64_t>::max(),
        unsigned_option, "Unsigned integer");
    check(Reply(bridge.act(request(unsigned_handle, "set_value", R"("9223372036854775806")")))
              .code() == "invalid_structure" && unsigned_field.writes == 0);
    check(Reply(bridge.act(request(unsigned_handle, "set_value", R"("9223372036854775807")")))
              .json.at("ok").flag());
    check(unsigned_field.writes == 1 && unsigned_field.bits == unsigned_option);
}

void test_agent_closed_query_authorization(IosNativeHost& host) {
    struct Panel {
        bool open = false;
        size_t openings = 0;
        size_t restores = 0;
    };
    const auto mount_panel = [](IosAgentBridge& owner, std::string label, Panel& state,
                                std::optional<IosAgentHandle> parent = std::nullopt) {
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
            .read = [&] { return IosAgentState{.is_open = state.open}; },
            .disclose = [&](const IosAgentInvocation& step) -> std::function<void()> {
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
    const auto mount_row = [](IosAgentBridge& owner, std::string label,
                              IosAgentHandle parent) {
        return owner.mount({
            .descriptor = descriptor(3, std::move(label), AgentPolicy::Allow),
            .parent = parent,
            .read = [] { return IosAgentState{.value = Literal{CodecId::GermanString24, 0, "row"}}; },
        });
    };

    IosAgentBridge bridge(&host);
    Panel outer;
    Panel inner;
    const auto outer_handle = mount_panel(bridge, "Outer", outer);
    const auto inner_handle = mount_panel(bridge, "Inner", inner, outer_handle);
    mount_row(bridge, "Deep value", inner_handle);

    size_t approvals = 0;
    bridge.set_options({
        .confirm = [&](std::string_view, const IosAgentInvocation& step) {
            check(step.reveal);
            ++approvals;
            return IosAgentDecision::Allow;
        },
    });
    const auto plain = JsonReader(bridge.query(R"({"text":"Deep value"})")).read();
    check(plain.at("entries").items().empty());
    check(approvals == 0 && !outer.open && !inner.open &&
          outer.openings == 0 && inner.openings == 0);

    const auto closed = JsonReader(bridge.query(
        R"({"text":"Deep value","closed":true})")).read();
    const auto& entries = closed.at("entries").items();
    check(entries.size() == 1 && entries.front().at("label").text() == "Deep value");
    check(approvals == 2 && !outer.open && !inner.open &&
          outer.openings == 1 && inner.openings == 1 &&
          outer.restores == 1 && inner.restores == 1);

    size_t denied = 0;
    bridge.set_options({
        .confirm = [&](std::string_view, const IosAgentInvocation& step) {
            check(step.reveal);
            ++denied;
            return IosAgentDecision::Deny;
        },
    });
    const auto rejected = JsonReader(bridge.query(
        R"({"text":"Deep value","closed":true})")).read();
    check(rejected.at("code").text() == "approval_denied");
    check(denied == 1 && !outer.open && !inner.open &&
          outer.restores == 1 && inner.restores == 1);

    IosAgentBridge sampling(&host);
    Panel rows;
    const auto rows_handle = mount_panel(sampling, "Rows", rows);
    for (int index = 1; index <= 4; ++index) {
        mount_row(sampling, "Row " + std::to_string(index), rows_handle);
    }
    size_t sampling_approvals = 0;
    sampling.set_options({
        .confirm = [&](std::string_view, const IosAgentInvocation& step) {
            check(step.reveal);
            ++sampling_approvals;
            return IosAgentDecision::Allow;
        },
    });
    const auto sampled = JsonReader(sampling.query(R"({"closed":true})")).read();
    check(sampled.at("entries").items().size() == 4);
    check(sampled.at("entries").source.find("Row 4") == std::string_view::npos);
    check(sampling_approvals == 1 && !rows.open &&
          rows.openings == 1 && rows.restores == 1);

    IosAgentBridge limited(&host);
    std::vector<Panel> panels(25);
    for (size_t index = 0; index < panels.size(); ++index) {
        const auto panel = mount_panel(
            limited, "Panel " + std::to_string(index), panels[index]);
        mount_row(limited, "Child " + std::to_string(index), panel);
    }
    size_t limit_approvals = 0;
    limited.set_options({
        .confirm = [&](std::string_view, const IosAgentInvocation& step) {
            check(step.reveal);
            ++limit_approvals;
            return IosAgentDecision::Allow;
        },
    });
    const auto bounded = JsonReader(limited.query(R"({"closed":true})")).read();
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

void test_agent_closed_query_retirement_recheck(IosNativeHost& host) {
    IosAgentBridge bridge(&host);
    IosAgentHandle target{};
    bool open = false;
    bool retire_after_open = false;
    size_t opened_reads = 0;
    size_t target_reads = 0;
    size_t approvals = 0;
    size_t openings = 0;
    size_t restores = 0;

    AgentNodeDescriptor section;
    section.template_id = 500;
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
            return IosAgentState{.is_open = open};
        },
        .disclose = [&](const IosAgentInvocation& step) -> std::function<void()> {
            check(step.reveal);
            open = true;
            ++openings;
            return [&] {
                open = false;
                ++restores;
            };
        },
    });

    auto control = descriptor(2, "Retired child", AgentPolicy::Allow);
    control.section_chain = {"Advanced"};
    target = bridge.mount({
        .descriptor = control,
        .parent = disclosure,
        .read = [&] {
            ++target_reads;
            return IosAgentState{
                .value = Literal{CodecId::GermanString24, 0, "retired"}};
        },
    });

    bridge.set_options({
        .confirm = [&](std::string_view, const IosAgentInvocation& step) {
            check(step.reveal);
            ++approvals;
            return IosAgentDecision::Allow;
        },
    });
    retire_after_open = true;
    const auto result = JsonReader(bridge.query(
        R"({"text":"Retired child","closed":true})")).read();
    check(result.at("entries").items().empty());
    check(!bridge.is_live(target) && target_reads == 0);
    check(approvals == 1 && !open && openings == 1 && restores == 1);
}

void test_agent_human_editing_rechecks(IosNativeHost& host) {
    IosAgentBridge bridge(&host);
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
        .read = [&] { return IosAgentState{.is_open = open}; },
        .disclose = [&](const IosAgentInvocation& step) -> std::function<void()> {
            check(step.reveal && step.action == "reveal");
            open = true;
            ++openings;
            return [&] {
                open = false;
                ++restores;
            };
        },
    });

    auto control = descriptor(2, "Agent value", AgentPolicy::Allow);
    control.section_chain = {"Advanced"};
    const auto target = bridge.mount({
        .descriptor = control,
        .parent = disclosure,
        .read = [&] {
            if (after_target_read) {
                auto callback = std::move(after_target_read);
                after_target_read = {};
                callback();
            }
            return IosAgentState{
                .value = Literal{CodecId::GermanString24, 0, "initial"}};
        },
        .dispatch = [&](const IosAgentInvocation&) {
            ++writes;
            return IosAgentDispatch{true, {}};
        },
    });
    const auto set = request(target, "set_value", R"("next")");

    bridge.set_options({
        .confirm = [&](std::string_view, const IosAgentInvocation& step) {
            check(step.reveal);
            host.set_human_editing(true);
            return IosAgentDecision::Allow;
        },
    });
    check(Reply(bridge.act(set)).code() == "human_editing");
    check(!open && openings == 0 && restores == 0 && writes == 0);
    host.end_human_editing();

    bridge.set_options({
        .confirm = [](std::string_view, const IosAgentInvocation& step) {
            check(step.reveal);
            return IosAgentDecision::Allow;
        },
    });
    after_target_read = [&] { host.set_human_editing(true); };
    check(Reply(bridge.act(set)).code() == "human_editing");
    check(!open && openings == 1 && restores == 1 && writes == 0);
    host.end_human_editing();
}

void test_agent_dispatch_generation_recheck(IosNativeHost& host) {
    IosAgentBridge bridge(&host);
    IosAgentHandle target{};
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
            return IosAgentState{.is_open = open};
        },
        .disclose = [&](const IosAgentInvocation& step) -> std::function<void()> {
            check(step.reveal);
            open = true;
            ++openings;
            return [&] {
                open = false;
                ++restores;
            };
        },
    });

    auto control = descriptor(2, "Agent value", AgentPolicy::Allow);
    control.section_chain = {"Advanced"};
    target = bridge.mount({
        .descriptor = control,
        .parent = disclosure,
        .read = [] { return IosAgentState{.value = Literal{CodecId::GermanString24, 0, "initial"}}; },
        .dispatch = [&](const IosAgentInvocation&) {
            ++writes;
            return IosAgentDispatch{true, {}};
        },
    });
    bridge.set_options({
        .confirm = [](std::string_view, const IosAgentInvocation& step) {
            check(step.reveal);
            return IosAgentDecision::Allow;
        },
    });
    retire_after_open = true;
    check(Reply(bridge.act(request(target, "set_value", R"("next")"))).code() == "stale_ref");
    check(!open && openings == 1 && restores == 1 && writes == 0);
}

void run_tests(UIWindow* window) {
    const std::string report = [NSHomeDirectory() stringByAppendingPathComponent:@"Documents/result"].UTF8String;
    std::ofstream out(report, std::ios::trunc);
    const std::pair<const char*, void(*)(IosNativeHost&)> tests[] = {
        {"mount, accessibility, scroll, and CoreText", test_mount},
        {"ImageIO, IOSurface, and spring", test_image_surface_and_spring},
        {"navigation, tab bar, sheet, and haptics", test_navigation_and_sheet},
        {"native editing, marked text, and deferred updates", test_editing},
        {"agent masking, confirmation, and authorize_expect", test_agent_policy_and_confirmation},
        {"agent disclosure rollback and numeric codecs", test_agent_disclosure_and_numeric_codec},
        {"agent exact closed integer domains", test_agent_closed_integer_domain},
        {"agent closed-query authorization and limits", test_agent_closed_query_authorization},
        {"agent closed-query retirement recheck", test_agent_closed_query_retirement_recheck},
        {"agent human-editing rechecks", test_agent_human_editing_rechecks},
        {"agent dispatch generation recheck", test_agent_dispatch_generation_recheck},
    };
    size_t passed = 0;
    for (const auto& [name, test] : tests) {
        @autoreleasepool {
            IosNativeHost host({
                .title = "Kova Tests",
                .input_kind = [](NodeId id) {
                    return id == 2 ? IosInputKind::Multiline : IosInputKind::SingleLine;
                },
            });
            window.rootViewController = host.navigation_controller();
            [window makeKeyAndVisible];
            [window layoutIfNeeded];
            try {
                test(host);
                out << "PASS " << name << std::endl;
                ++passed;
            } catch (const std::exception& error) {
                out << "FAIL " << name << " (" << error.what() << ')' << std::endl;
            }
            window.rootViewController = nil;
        }
    }
    out.close();

    // Let UIKit finish the presentation and queued dismissal on the main queue.
    auto host = std::make_shared<IosNativeHost>();
    window.rootViewController = host->navigation_controller();
    [window makeKeyAndVisible];
    [window layoutIfNeeded];
    unsigned resolutions = 0;
    bool approved = false;
    bool shown = host->present_confirmation("Manual approval", [&](bool allowed) {
        ++resolutions;
        approved = allowed;
    });
    host->resolve_confirmation(true);
    host->resolve_confirmation(false);
    const bool resolved_once = shown && approved && resolutions == 1 && !host->confirmation_visible();
    const size_t total = std::size(tests) + 2;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        const bool dismissed = host->navigation_controller().topViewController.presentedViewController == nil;
        window.rootViewController = nil;

        auto pending_host = std::make_shared<IosNativeHost>();
        window.rootViewController = pending_host->navigation_controller();
        [window makeKeyAndVisible];
        [window layoutIfNeeded];
        unsigned pending_resolutions = 0;
        bool pending_approved = true;
        const bool pending_shown = pending_host->present_confirmation(
            "Pending teardown approval", [&](bool allowed) {
                ++pending_resolutions;
                pending_approved = allowed;
            });
        auto* pending_navigation = pending_host->navigation_controller();
        pending_host.reset();
        const bool pending_resolved =
            pending_shown && pending_resolutions == 1 && !pending_approved;

        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2),
                       dispatch_get_main_queue(), ^{
            const bool confirmed = resolved_once && dismissed;
            const bool dismissed_on_teardown =
                pending_navigation.topViewController.presentedViewController == nil;
            const bool torn_down = pending_resolved && dismissed_on_teardown;
            const size_t completed = passed + confirmed + torn_down;
            std::ofstream summary(report, std::ios::app);
            summary << (confirmed ? "PASS " : "FAIL ")
                    << "native confirmation resolves once and dismisses\n";
            summary << (torn_down ? "PASS " : "FAIL ")
                    << "native confirmation resolves and dismisses on teardown\n";
            summary << completed << '/' << total << " iOS native host contracts passed\n";
            summary << (completed == total ? "RESULT PASS" : "RESULT FAIL") << std::endl;
            window.rootViewController = nil;
        });
    });
}

} // namespace

@interface KovaIosTestScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic) BOOL ranTests;
@end

@implementation KovaIosTestScene
- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session
      options:(UISceneConnectionOptions*)options {
    (void)session;
    (void)options;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene*)scene];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
}

- (void)sceneDidBecomeActive:(UIScene*)scene {
    (void)scene;
    if (self.ranTests) return;
    self.ranTests = YES;
    dispatch_async(dispatch_get_main_queue(), ^{ run_tests(self.window); });
}
@end

@interface KovaIosTestApp : UIResponder <UIApplicationDelegate>
@end
@implementation KovaIosTestApp
@end

int main(int argc, char** argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(KovaIosTestApp.class));
    }
}
