#include "kova/ui_host/ios_host.hpp"
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <source_location>
#include <span>
#include <vector>

namespace {
using namespace kova::ui;
using namespace kova::ui_host;

void check(bool cond, std::source_location at = std::source_location::current()) {
    if (!cond) throw std::runtime_error("line " + std::to_string(at.line()));
}

struct Batch {
    FrameArena arena;
    void create(NodeId id, NodeId parent, PrimitiveKind kind, Role role, std::string_view name) {
        KovaMountOp op{.opcode = KOVA_MOUNT_CREATE_NODE, .node_id = id};
        op.payload.create = {{parent, 0}, 0, static_cast<uint8_t>(kind), static_cast<uint8_t>(role), 0, 0, arena.copy_string(name)};
        arena.push(op);
    }
    void bounds(NodeId id, kova::ui::Rect rect) {
        KovaMountOp op{.opcode = KOVA_MOUNT_SET_BOUNDS, .node_id = id};
        op.payload.bounds = {rect, 1};
        arena.push(op);
    }
    void text(NodeId id, std::string_view value) {
        KovaMountOp op{.opcode = KOVA_MOUNT_SET_TEXT, .node_id = id};
        op.payload.text = {arena.copy_string(value), apple_common::tabular_nums, 18};
        arena.push(op);
    }
    void composite(NodeId id, Composite value) {
        KovaMountOp op{.opcode = KOVA_MOUNT_SET_COMPOSITE, .node_id = id};
        op.payload.composite = value;
        arena.push(op);
    }
    void apply(IosNativeHost& host) { host.apply(arena.seal()); }
};

void test_mount_and_virtual_ax(IosNativeHost& host) {
    Batch batch;
    batch.create(1, 0, PrimitiveKind::Scroll, Role::List, "Results");
    batch.bounds(1, {10, 15, 240, 100});
    batch.create(2, 1, PrimitiveKind::Text, Role::Heading, "Totals");
    batch.bounds(2, {0, 0, 210, 48});
    batch.text(2, "office Cafe");
    batch.create(3, 1, PrimitiveKind::Canvas, Role::Group, "DrawnSurface");
    batch.bounds(3, {0, 50, 200, 40});
    batch.apply(host);

    UIScrollView* scroll = (UIScrollView*)host.hatch<UIView>(1);
    check([scroll isKindOfClass:UIScrollView.class]);
    check((host.hatch<UIView>(2).accessibilityTraits & UIAccessibilityTraitHeader) != 0);
    const auto tree = host.accessibility_tree_json();
    check(tree.find("AXList") != std::string::npos && tree.find("Results") != std::string::npos);

    KovaVirtualAxItemC vitem{1u, 4u, 0u, 1u, 0u, "cite-1", 6u, "[1.2]", 5u, "", 0u, {8.f, 4.f, 36.f, 18.f}};
    check(host.set_virtual_ax_subtree(3, std::span<const KovaVirtualAxItemC>(&vitem, 1)));
    check(host.hatch<UIView>(3).accessibilityElements.count == 1);

    batch.arena.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 1});
    batch.apply(host);
    check(host.node_count() == 0 && scroll.superview == nil);
}

void test_iosurface_and_editing(IosNativeHost& host) {
    Batch batch;
    batch.create(1, 0, PrimitiveKind::Input, Role::TextBox, "Single line");
    batch.create(2, 0, PrimitiveKind::Canvas, Role::None, "");
    batch.bounds(1, {0, 0, 200, 36});
    batch.bounds(2, {0, 40, 32, 32});
    batch.text(1, "initial");
    batch.apply(host);
    check([host.hatch<UIView>(1) isKindOfClass:UITextField.class]);

    NSDictionary* props = @{
        (__bridge NSString*)kIOSurfaceWidth : @32, (__bridge NSString*)kIOSurfaceHeight : @32,
        (__bridge NSString*)kIOSurfaceBytesPerElement : @4, (__bridge NSString*)kIOSurfacePixelFormat : @(0x42475241),
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    check(surface != nullptr);
    host.set_gpu_surface(2, surface, 2);
    CALayer* layer = host.hatch<CALayer>(2);
    check(layer.contents == (__bridge id)surface && layer.contentsScale == 2);
    CFRelease(surface);
    host.set_gpu_surface(2, nullptr);
    check(layer.contents == nil);
}

void run_tests(UIWindow* window) {
    const std::string report = [NSHomeDirectory() stringByAppendingPathComponent:@"Documents/result"].UTF8String;
    std::ofstream out(report, std::ios::trunc);
    IosNativeHost host({.title = "Kova Tests"});
    window.rootViewController = host.navigation_controller();
    [window makeKeyAndVisible];
    [window layoutIfNeeded];
    test_mount_and_virtual_ax(host);
    test_iosurface_and_editing(host);
    out << "PASS iOS native UIKit & VirtualAX contracts\nRESULT PASS" << std::endl;
    window.rootViewController = nil;
}
} // namespace

@interface KovaIosTestScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic) BOOL ranTests;
@end
@implementation KovaIosTestScene
- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)s options:(UISceneConnectionOptions*)o {
    (void)s; (void)o;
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
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(KovaIosTestApp.class)); }
}
