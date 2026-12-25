#include "kova/pal/kova_render_pal.h"
#include "kova/pal/kova_scene_pal.h"
#include "kova/ui_host/win32_host.hpp"

#ifdef __APPLE__
#include "kova/ui_host/macos_host.hpp"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#endif

#if defined(KOVA_HAVE_GTK4)
#include "kova/ui_host/gtk4_host.hpp"
#include <gtk/gtk.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <semaphore>
#include <thread>
#include <vector>


using namespace kova::ui;
using namespace std::chrono_literals;

namespace {

void check(bool result, const char* message) {
    if (!result) {
        std::cerr << message << '\n';
        std::abort();
    }
}

struct Surface final : GpuSurface {};

struct RenderProbe {
    std::binary_semaphore entered{0};
    std::binary_semaphore resume{0};
    std::thread::id thread;
    std::thread::id shutdown_thread;
    std::atomic<unsigned> renders{0};
    std::atomic<bool> block_for_stop{false};
    bool stopped = false;
    bool destroyed = false;
};

class Renderer final : public GpuRenderer {
public:
    explicit Renderer(RenderProbe& probe) : probe_(probe) {}
    ~Renderer() override { probe_.destroyed = true; }

    void resize(GpuViewport viewport) noexcept override { viewport_ = viewport; }

    std::shared_ptr<const GpuSurface> render(std::stop_token stop) noexcept override {
        const auto count = ++probe_.renders;
        probe_.thread = std::this_thread::get_id();
        if (count == 1 || probe_.block_for_stop) {
            probe_.entered.release();
            if (count == 1) {
                probe_.resume.acquire();
            } else {
                std::binary_semaphore canceled{0};
                std::stop_callback callback(stop, [&] { canceled.release(); });
                canceled.acquire();
                probe_.stopped = stop.stop_requested();
            }
        }
        check(viewport_.pixel_width > 0 && viewport_.pixel_height > 0, "rendered an empty viewport");
        return std::make_shared<Surface>();
    }

    void shutdown() noexcept override { probe_.shutdown_thread = std::this_thread::get_id(); }

private:
    RenderProbe& probe_;
    GpuViewport viewport_;
};

GpuFrame next_frame(GpuViewHost& host) {
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    do {
        if (auto frame = host.take_frame()) return std::move(*frame);
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    check(false, "frame was not published");
    std::abort();
}

void test_render_thread() {
    RenderProbe probe;
    GpuViewHost host(std::make_unique<Renderer>(probe));
    host.resize({200, 100, 1});
    check(probe.entered.try_acquire_for(4s), "render thread did not start");
    const auto render_thread = probe.thread;
    check(render_thread != std::this_thread::get_id(), "render ran on the UI thread");
    check(!host.take_frame(), "unfinished frame escaped");
    const GpuViewport resized{500, 300, 2};
    host.resize(resized);
    std::thread engine([&] {
        check(render_thread != std::this_thread::get_id(), "render ran on the engine thread");
        for (int i = 0; i < 1000; ++i) host.request_frame();
    });
    engine.join();
    probe.resume.release();
    const auto frame = next_frame(host);
    check(frame.viewport == resized && frame.sequence == 2, "resize did not discard the stale frame");
    host.request_frame();
    check(next_frame(host).sequence == 3, "new frame was not submitted");
    check(!host.take_frame(), "frame was delivered twice");

    probe.block_for_stop = true;
    host.request_frame();
    check(probe.entered.try_acquire_for(4s), "cancelable render did not start");
    host.shutdown();
    host.shutdown();
    check(probe.stopped && probe.destroyed && probe.shutdown_thread == render_thread,
          "renderer did not stop and release on its own thread");
    check(!host.take_frame() && frame.surface, "shutdown did not preserve the presented frame");
}

void test_hatch() {
    static_assert(!std::is_convertible_v<Hatch<AppKitView>, Hatch<Win32View>>);
    static_assert(!std::is_convertible_v<HatchView<AppKitView>, HatchView<Win32View>>);
    int native = 0;
    const auto raw = reinterpret_cast<uintptr_t>(&native);
    HatchRegistry registry;
    const auto key = registry.publish<AppKitView>(raw);
    HatchRegistry other_registry;
    check(!other_registry.revoke(key), "foreign registry revoked a view");

    std::optional<HatchView<AppKitView>> escaped;
    check(HatchRegistry::with_view(key, [&](HatchView<AppKitView> view) {
        check(view.raw() == raw, "live hatch resolved incorrectly");
        escaped = view;
        std::thread other([&] {
            check(!view.raw() && !HatchRegistry::with_view(key, [](auto) {}),
                  "hatch crossed UI thread affinity");
        });
        other.join();
    }), "live hatch failed to acquire");
    check(escaped->raw() == 0, "hatch lease survived its scope");

    const auto appkit = static_cast<uint32_t>(NativeViewKind::AppKit);
    const auto win32 = static_cast<uint32_t>(NativeViewKind::Win32);
    check(!kova_ui_hatch_acquire(key.key(), win32), "wrong native kind was accepted at the ABI");
    const auto lease = kova_ui_hatch_acquire(key.key(), appkit);
    check(lease && kova_ui_hatch_resolve(lease, appkit) == raw &&
              !kova_ui_hatch_resolve(lease, win32), "ABI lease did not check its kind");
    check(registry.revoke(key) && !kova_ui_hatch_resolve(lease, appkit),
          "unmount left an active lease valid");
    kova_ui_hatch_release(lease);
    const auto replacement = registry.publish<AppKitView>(raw);
    check(replacement.key() != key.key() && !HatchRegistry::with_view(key, [](auto) {}),
          "stale hatch resolved a replacement view");

    auto transferred = std::make_unique<HatchRegistry>();
    const auto transferred_key = transferred->publish<AppKitView>(raw);
    const auto outstanding = kova_ui_hatch_acquire(transferred_key.key(), appkit);
    check(outstanding != 0, "could not acquire before registry transfer");
    std::thread teardown([owner = std::move(transferred)]() mutable { owner.reset(); });
    teardown.join();
    check(!kova_ui_hatch_resolve(outstanding, appkit) &&
              !HatchRegistry::with_view(transferred_key, [](auto) {}),
          "cross-thread teardown left a live registration or lease");
    kova_ui_hatch_release(outstanding);

    Hatch<Gtk4View> destroyed;
    {
        HatchRegistry temporary;
        destroyed = temporary.publish<Gtk4View>(raw);
    }
    check(!HatchRegistry::with_view(destroyed, [](auto) {}), "destroyed registry left a live key");
}

void test_win32_layer_plan() {
    using namespace kova::ui_host;
    Win32ContractNode scroll; scroll.id = 1; scroll.surface = Win32Surface::Scroll; scroll.bounds = {10, 15, 100, 50}; scroll.composite.opacity = .5f; scroll.composite.scroll_x = 5;
    Win32ContractNode gpu; gpu.id = 2; gpu.parent = 1; gpu.bounds = {12, 7, 90, 30}; gpu.composite.opacity = .5f; gpu.paint.radius = 4;
    Win32ContractNode popup; popup.id = 3; popup.parent = 1; popup.surface = Win32Surface::Overlay; popup.bounds = {5, 5, 20, 20};
    Win32ContractNode web; web.id = 4; web.parent = 1; web.bounds = {0, 0, 100, 30};
    Win32ContractNode approval; approval.id = 5; approval.surface = Win32Surface::Overlay;
    Win32ContractNode foreground; foreground.id = 6; foreground.parent = 1; foreground.bounds = {0, 0, 50, 50}; foreground.composite.opacity = .75f;
    Win32ContractNode gpu_child; gpu_child.id = 7; gpu_child.parent = 2; gpu_child.bounds = {0, 0, 30, 20};
    const Win32ContractNode tree[]{scroll, gpu, gpu_child, popup, web, foreground, approval};
    const Win32SurfaceBinding surfaces[]{{2, Win32LayerKind::GpuView}, {4, Win32LayerKind::WebView2}};

    const auto plain = plan_win32_layers(tree, {}, 2);
    check(plain.size() == 1 && plain[0].paint_nodes == std::vector<NodeId>{1, 2, 7, 3, 4, 6, 5},
          "normal windows require a single paint band");

    const auto layered = plan_win32_layers(tree, surfaces, 2);
    check(layered.size() == 11 && layered[0].paint_nodes.empty() &&
              layered[1].kind == Win32LayerKind::OpacityGroup && layered[1].node_id == 1 &&
              layered[1].parent_group == kNoNode && layered[1].opacity == .5f &&
              layered[2].parent_group == 1 && layered[2].paint_nodes == std::vector<NodeId>{1} &&
              layered[3].kind == Win32LayerKind::OpacityGroup && layered[3].node_id == 2 &&
              layered[3].parent_group == 1 && layered[3].opacity == .5f &&
              layered[4].parent_group == 2 && layered[4].paint_nodes == std::vector<NodeId>{2} &&
              layered[5].parent_group == 2 && layered[5].kind == Win32LayerKind::GpuView &&
              layered[6].parent_group == 2 && layered[6].paint_nodes == std::vector<NodeId>{7} &&
              layered[7].parent_group == 1 && layered[7].paint_nodes == std::vector<NodeId>{4} &&
              layered[8].parent_group == 1 && layered[8].kind == Win32LayerKind::WebView2 &&
              layered[9].parent_group == 1 && layered[9].paint_nodes == std::vector<NodeId>{6} &&
              layered[9].overlay_nodes == std::vector<NodeId>{3} &&
              layered[10].parent_group == kNoNode && layered[10].overlay_nodes == std::vector<NodeId>{5},
          "mixed subtree backgrounds, surfaces, and foreground bands must share their opacity groups");

    const auto& layer = layered[5];
    const auto clip = layer.scroll_clip.value_or(kova::ui::Rect{});
    check(layer.transform == std::array<float, 6>{1, 0, 0, 1, 34, 44} &&
              layer.viewport == GpuViewport{180, 60, 2} && layer.opacity == 1 &&
              layer.radius == 8 && layer.local_clip.w == 180 && layer.local_clip.h == 60 &&
              clip.x == 20 && clip.y == 30 && clip.w == 200 && clip.h == 100,
          "the GPU visual must keep its DPI and clipping and inherit opacity from its group");

    Win32NativeHost host;
    FrameArena arena;
    for (const auto& node : tree) {
        KovaMountOp create{}; create.opcode = static_cast<uint8_t>(MountOpcode::CreateNode); create.node_id = node.id;
        create.payload.create.placement.parent = node.parent;
        create.payload.create.primitive = static_cast<uint8_t>(node.surface == Win32Surface::Overlay ? PrimitiveKind::Overlay : PrimitiveKind::View);
        arena.push(create);
        KovaMountOp bounds{}; bounds.opcode = KOVA_MOUNT_SET_BOUNDS; bounds.node_id = node.id; bounds.payload.bounds.rect = node.bounds; arena.push(bounds);
        KovaMountOp composite{}; composite.opcode = KOVA_MOUNT_SET_COMPOSITE; composite.node_id = node.id; composite.payload.composite = node.composite; arena.push(composite);
    }
    host.apply(arena.seal());
    RenderProbe probe;
    auto renderer = std::make_shared<GpuViewHost>(std::make_unique<Renderer>(probe));
    host.set_gpu_view(2, renderer);
    host.set_webview2_visual(4, [](IDCompositionVisual*, GpuViewport) { return true; });
    const auto mounted = host.composition_layers();
    check(mounted.size() == layered.size() && mounted[5].node_id == 2 && mounted[8].node_id == 4 &&
              mounted[5].parent_group == 2 && mounted[8].parent_group == 1 &&
              mounted.back().overlay_nodes == layered.back().overlay_nodes,
          "the host did not use the layered paint plan");
    KovaMountOp remove{};
    remove.opcode = static_cast<uint8_t>(MountOpcode::RemoveNode);
    remove.node_id = 2;
    arena.push(remove);
    host.apply(arena.seal());
    check(probe.destroyed && host.composition_layers().size() == 6,
          "node removal left a GPU renderer or its opacity group mounted");
    host.set_webview2_visual(4, {});
    check(host.composition_layers().size() == 1, "detached window retained its foreground swap chain plan");
}

void test_gpu_offscreen_replay() {
    // Valid empty RTP2 tape: magic 0x52545032u (LE) followed by op_count = 0.
    const std::array<uint8_t, 8> empty_tape{0x32, 0x50, 0x54, 0x52, 0x00, 0x00, 0x00, 0x00};
    const std::array<uint8_t, 8> bad_magic_tape{0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    const std::array<uint8_t, 4> truncated_tape{0x32, 0x50, 0x54, 0x52};

    std::array<uint8_t, 64> sentinel{};
    const auto expect_reject = [&](uint8_t* dst, uint32_t w, uint32_t h, uint32_t stride,
                                   const uint8_t* tape, size_t tape_len,
                                   const kova_ui_rect_c_t* clips, size_t clip_count,
                                   bool clear_clips, const char* msg) {
        sentinel.fill(0x5a);
        const bool ok = kova_pal_gpu_offscreen_replay_rgba(
            dst, w, h, stride, tape, tape_len, nullptr, 0, clips, clip_count, clear_clips);
        const bool untouched = std::all_of(sentinel.begin(), sentinel.end(),
                                           [](uint8_t b) { return b == 0x5a; });
        check(!ok && untouched, msg);
    };

    // Critical stride boundary checks (including 32-bit width * 4u wrap-around cases).
    expect_reject(sentinel.data(), 0x40000001u, 1, 4, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "wrapped width * 4u (0x40000001) stride must be rejected");
    expect_reject(sentinel.data(), 0x40000000u, 1, 4, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "wrapped width * 4u (0x40000000) stride must be rejected");
    expect_reject(sentinel.data(), 0x80000001u, 1, 4, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "wrapped width * 4u (0x80000001) stride must be rejected");
    expect_reject(sentinel.data(), 2, 1, 7, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "stride below width * 4 must be rejected");
    expect_reject(sentinel.data(), 1, 1, 3, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "stride below 4 bytes for 1px row must be rejected");

    // Zero dimensions, null pointers, clip state, and invalid RTP2 tapes must fail closed.
    expect_reject(sentinel.data(), 0, 1, 4, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "zero width must be rejected");
    expect_reject(sentinel.data(), 1, 0, 4, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "zero height must be rejected");
    expect_reject(sentinel.data(), 16385, 1, 65540, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "width above 16384 must be rejected");
    expect_reject(sentinel.data(), 1, 16385, 4, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "height above 16384 must be rejected");
    expect_reject(nullptr, 2, 2, 8, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, true, "null output buffer must be rejected");
    expect_reject(sentinel.data(), 2, 2, 8, nullptr, empty_tape.size(),
                  nullptr, 0, true, "null tape pointer must be rejected");
    expect_reject(sentinel.data(), 2, 2, 8, empty_tape.data(), 0,
                  nullptr, 0, true, "zero tape length must be rejected");
    const kova_ui_rect_c_t clip{0, 0, 1, 1};
    expect_reject(sentinel.data(), 2, 2, 8, empty_tape.data(), empty_tape.size(),
                  &clip, 1, true, "non-empty clip list must be rejected");
    expect_reject(sentinel.data(), 2, 2, 8, empty_tape.data(), empty_tape.size(),
                  nullptr, 0, false, "clear_clips=false must be rejected");
    const float anim_slot = 1.0f;
    sentinel.fill(0x5a);
    check(!kova_pal_gpu_offscreen_replay_rgba(sentinel.data(), 2, 2, 8, empty_tape.data(), empty_tape.size(),
                                              &anim_slot, 1, nullptr, 0, true) &&
              std::all_of(sentinel.begin(), sentinel.end(), [](uint8_t b) { return b == 0x5a; }),
          "non-zero anim slot_count must be rejected");
    sentinel.fill(0x5a);
    check(!kova_pal_gpu_offscreen_replay_rgba(sentinel.data(), 2, 2, 8, empty_tape.data(), empty_tape.size(),
                                              nullptr, 1, nullptr, 0, true) &&
              std::all_of(sentinel.begin(), sentinel.end(), [](uint8_t b) { return b == 0x5a; }),
          "null anim_slots with non-zero slot_count must be rejected");
    expect_reject(sentinel.data(), 2, 2, 8, bad_magic_tape.data(), bad_magic_tape.size(),
                  nullptr, 0, true, "invalid RTP2 magic must be rejected");
    expect_reject(sentinel.data(), 2, 2, 8, truncated_tape.data(), truncated_tape.size(),
                  nullptr, 0, true, "truncated RTP2 tape must be rejected");

    if (kova_pal_gpu_offscreen_probe()) {
        // Empty valid RTP2 tape must succeed with a clear-only pass and never write past stride * height.
        constexpr uint32_t width = 4;
        constexpr uint32_t height = 3;
        constexpr uint32_t stride = 20; // 16 pixel bytes + 4 padding bytes per row
        constexpr size_t guard = 16;
        constexpr size_t surface_bytes = static_cast<size_t>(stride) * height;
        std::vector<uint8_t> guarded(guard + surface_bytes + guard, 0x5a);

        const bool ok = kova_pal_gpu_offscreen_replay_rgba(
            guarded.data() + guard, width, height, stride,
            empty_tape.data(), empty_tape.size(), nullptr, 0, nullptr, 0, true);
        check(ok, "empty valid RTP2 tape must succeed on native GPU offscreen backend");

        for (size_t i = 0; i < guard; ++i) {
            check(guarded[i] == 0x5a, "offscreen replay wrote before output buffer");
            check(guarded[guard + surface_bytes + i] == 0x5a,
                  "offscreen replay wrote past stride * height");
        }
        for (uint32_t y = 0; y < height; ++y) {
            const size_t row = guard + static_cast<size_t>(y) * stride;
            for (uint32_t x = 0; x < width * 4u; ++x) {
                check(guarded[row + x] == 0x00, "empty valid RTP2 tape did not clear pixels to zero");
            }
            for (uint32_t x = width * 4u; x < stride; ++x) {
                check(guarded[row + x] == 0x5a, "empty valid RTP2 tape overwrote row padding");
            }
        }

        // Non-empty valid FillRect RTP2 tape: magic 0x52545032u, op_count=1, opcode=3, radius=0.0f.
        std::vector<uint8_t> rect_tape;
        const auto push_u32 = [&](uint32_t v) {
            rect_tape.push_back(static_cast<uint8_t>(v & 0xffu));
            rect_tape.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
            rect_tape.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
            rect_tape.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
        };
        const auto push_f32 = [&](float f) {
            uint32_t bits = 0;
            std::memcpy(&bits, &f, sizeof(bits));
            push_u32(bits);
        };
        push_u32(0x52545032u); // magic
        push_u32(1u);          // op_count
        push_u32(3u);          // FillRect opcode
        push_f32(1.0f);        // x
        push_f32(1.0f);        // y
        push_f32(2.0f);        // w
        push_f32(1.0f);        // h
        push_u32(0x112233ffu); // rgba (R=0x11, G=0x22, B=0x33, A=0xff)
        push_f32(0.0f);        // radius

        std::fill(guarded.begin(), guarded.end(), 0x5a);
        const bool rect_ok = kova_pal_gpu_offscreen_replay_rgba(
            guarded.data() + guard, width, height, stride,
            rect_tape.data(), rect_tape.size(), nullptr, 0, nullptr, 0, true);
        check(rect_ok, "FillRect RTP2 tape must succeed on native GPU offscreen backend");
        for (size_t i = 0; i < guard; ++i) {
            check(guarded[i] == 0x5a, "FillRect replay wrote before output buffer");
            check(guarded[guard + surface_bytes + i] == 0x5a,
                  "FillRect replay wrote past stride * height");
        }
        for (uint32_t y = 0; y < height; ++y) {
            const size_t row = guard + static_cast<size_t>(y) * stride;
            for (uint32_t x = 0; x < width; ++x) {
                const size_t px = row + static_cast<size_t>(x) * 4u;
                const bool inside = (y == 1 && (x == 1 || x == 2));
                if (inside) {
                    check(guarded[px] == 0x11 && guarded[px + 1] == 0x22 &&
                              guarded[px + 2] == 0x33 && guarded[px + 3] == 0xff,
                          "FillRect interior pixel RGBA did not match expected color");
                } else {
                    check(guarded[px] == 0x00 && guarded[px + 1] == 0x00 &&
                              guarded[px + 2] == 0x00 && guarded[px + 3] == 0x00,
                          "FillRect exterior pixel was not cleared to zero");
                }
            }
            for (uint32_t x = width * 4u; x < stride; ++x) {
                check(guarded[row + x] == 0x5a, "FillRect replay overwrote row padding");
            }
        }
    } else {
        expect_reject(sentinel.data(), 2, 2, 8, empty_tape.data(), empty_tape.size(),
                      nullptr, 0, true, "unsupported host must fail closed without touching buffer");
    }
}

#ifdef __APPLE__
class SurfaceRenderer final : public GpuRenderer {
public:
    void resize(GpuViewport viewport) noexcept override { viewport_ = viewport; }
    std::shared_ptr<const GpuSurface> render(std::stop_token) noexcept override {
        @autoreleasepool {
            NSDictionary* properties = @{
                (__bridge NSString*)kIOSurfaceWidth: @(viewport_.pixel_width),
                (__bridge NSString*)kIOSurfaceHeight: @(viewport_.pixel_height),
                (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
                (__bridge NSString*)kIOSurfacePixelFormat: @(0x42475241), // BGRA
            };
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
            check(surface != nullptr, "IOSurface allocation failed");
            id_.store(IOSurfaceGetID(surface));
            auto frame = kova::ui_host::macos_gpu_surface(surface);
            CFRelease(surface);
            return frame;
        }
    }

    IOSurfaceID id() const { return id_.load(); }

private:
    GpuViewport viewport_;
    std::atomic<IOSurfaceID> id_{0};
};

void test_macos_composition() {
    using namespace kova::ui_host;
    MacOsNativeHost mac;
    FrameArena arena;
    const auto make_node = [&](NodeId id, NodeId parent) {
        KovaMountOp create{}; create.node_id = id; create.opcode = static_cast<uint8_t>(MountOpcode::CreateNode);
        create.payload.create.placement.parent = parent; arena.push(create);
        KovaMountOp bounds{}; bounds.node_id = id; bounds.opcode = static_cast<uint8_t>(MountOpcode::SetBounds);
        bounds.payload.bounds.rect = {0, 0, 24, 12}; arena.push(bounds);
    };
    make_node(1, kNoNode);
    make_node(2, 1);
    mac.apply(arena.seal());

    const auto hatch = mac.hatch(1);
    NSView* node = (__bridge NSView*)mac.native_view_of(1);
    check(HatchRegistry::with_view(hatch, [&](auto view) {
        check(appkit_view(view) == node, "AppKit hatch resolved a different NSView");
    }), "AppKit hatch failed to acquire");

    auto renderer = std::make_unique<SurfaceRenderer>();
    auto* renderer_ptr = renderer.get();
    auto gpu = std::make_shared<GpuViewHost>(std::move(renderer));
    mac.set_gpu_view(1, gpu);
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    size_t presented = 0;
    while (!(presented = mac.present_gpu_frames()) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    check(presented == 1 && node.subviews.count == 2 && (__bridge void*)node.subviews.lastObject ==
              mac.native_view_of(2), "GPU layer was not placed below native children");
    NSView* gpu_view = node.subviews.firstObject;
    CFTypeRef contents = (__bridge CFTypeRef)gpu_view.layer.contents;
    check(contents && CFGetTypeID(contents) == IOSurfaceGetTypeID(),
          "CALayer contents is not an IOSurface");
    IOSurfaceRef surface = (IOSurfaceRef)contents;
    check(IOSurfaceGetID(surface) == renderer_ptr->id() &&
              IOSurfaceGetWidth(surface) == 24 && IOSurfaceGetHeight(surface) == 12,
          "CALayer did not receive the original IOSurface");

    KovaMountOp remove{};
    remove.node_id = 1;
    remove.opcode = static_cast<uint8_t>(MountOpcode::RemoveNode);
    arena.push(remove);
    mac.apply(arena.seal());
    check(!HatchRegistry::with_view(hatch, [](auto) {}) && !gpu->take_frame() &&
              mac.present_gpu_frames() == 0 && gpu_view.layer.contents == nil,
          "unmount left an AppKit hatch or GPU surface attached");
}

void test_macos_wake_lifecycle() {
    using namespace kova::ui_host;
    auto drain = [] { CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, false); };
    auto take_wakes = [](MacOsNativeHost& h, uint64_t expected_gen) {
        size_t wakes = 0;
        while (auto ev = h.next_desktop_event()) {
            if (ev->kind == MacOsEventKind::Wake) {
                check(ev->generation == expected_gen, "wake delivered with unexpected generation");
                ++wakes;
            }
        }
        return wakes;
    };
    {
        MacOsNativeHost doomed;
        doomed.create_window();
        check(doomed.wake_async(doomed.window_generation()), "wake_async failed before destruction");
    }
    drain();
    MacOsNativeHost host;
    host.create_window();
    const uint64_t g1 = host.window_generation();
    check(host.wake_async(g1), "wake_async failed on open window");
    host.close_window();
    drain();
    check(!host.window_open() && !host.next_desktop_event() && host.stale_wake_drops() == 1,
          "closed-window queued wake must count as stale without delivering an event");
    host.create_window();
    const uint64_t g2 = host.window_generation();
    check(g2 > g1 && host.wake_async(g2), "wake_async failed on reopened window");
    host.close_window();
    host.create_window();
    const uint64_t g3 = host.window_generation();
    check(g3 > g2 && !host.wake_async(g2) && host.stale_wake_drops() == 2, "stale generation was not dropped");
    MacOsNativeHost* hp = &host;
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{ check(hp->wake_async(g3), "re-coalesce failed"); });
    check(host.wake_async(g3), "wake_async failed on new generation");
    drain();
    drain();
    check(take_wakes(host, g3) == 1 && host.stale_wake_drops() == 3, "stale wake leaked or broke wake_queued");
    check(host.wake_async(g3) && host.wake_async(g3) && host.wake_async(0), "duplicate wake_async failed");
    drain();
    check(take_wakes(host, g3) == 1, "duplicate wakes did not coalesce");
    host.close_window();
}
#endif

#if defined(KOVA_HAVE_GTK4)
class GtkRenderer final : public GpuRenderer {
public:
    void resize(GpuViewport viewport) noexcept override { viewport_ = viewport; }
    std::shared_ptr<const GpuSurface> render(std::stop_token) noexcept override {
        auto memory = std::make_shared<kova::ui_host::Gtk4MemorySurface>();
        memory->stride = viewport_.pixel_width * 4;
        memory->bytes.resize(memory->stride * viewport_.pixel_height, std::byte{0xff});
        auto frame = std::make_shared<kova::ui_host::Gtk4DmaBufSurface>();
        frame->fallback = std::move(memory);
        return frame;
    }

private:
    GpuViewport viewport_;
};

void test_gtk4_composition() {
    using namespace kova::ui_host;
    Gtk4NativeHost gtk;
    if (!gtk.initialize_native()) {
        std::cout << "GTK4 presentation test skipped because no display is available\n";
        return;
    }
    FrameArena arena;
    for (const NodeId id : {1u, 2u, 3u}) {
        KovaMountOp create{}; create.opcode = static_cast<uint8_t>(MountOpcode::CreateNode); create.node_id = id;
        create.payload.create.placement.parent = id == 1 ? kNoNode : 1;
        if (id == 2) create.payload.create.primitive = static_cast<uint8_t>(kova::ui_host::PrimitiveKind::Canvas);
        if (id == 3) create.payload.create.primitive = static_cast<uint8_t>(kova::ui_host::PrimitiveKind::Input);
        arena.push(create);
        KovaMountOp bounds{}; bounds.node_id = id; bounds.opcode = static_cast<uint8_t>(MountOpcode::SetBounds);
        bounds.payload.bounds.rect = {0, 0, 24, 12}; arena.push(bounds);
    }
    gtk.apply(arena.seal());
    auto renderer = std::make_shared<GpuViewHost>(std::make_unique<GtkRenderer>());
    gtk.set_gpu_view(1, renderer);
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (!gtk.present_gpu_frames() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    GtkWidget* node = gtk.native_widget(1);
    GtkWidget* picture = gtk_widget_get_first_child(node);
    check(GTK_IS_PICTURE(picture) && gtk_widget_get_next_sibling(picture) ==
              gtk_widget_get_parent(gtk.native_widget(2)), "GTK4 GPU view covered a native child");
    GtkWidget* entry = gtk.native_widget(3);
    check(GTK_IS_ENTRY(entry) && gtk_widget_get_next_sibling(gtk_widget_get_parent(gtk.native_widget(2))) ==
              gtk_widget_get_parent(entry), "GTK4 input must be above the canvas");
    GdkPaintable* texture = gtk_picture_get_paintable(GTK_PICTURE(picture));
    const int scale = gtk_widget_get_scale_factor(picture);
    check(GDK_IS_MEMORY_TEXTURE(texture) && gdk_texture_get_width(GDK_TEXTURE(texture)) == 24 * scale &&
              gdk_texture_get_height(GDK_TEXTURE(texture)) == 12 * scale, "GTK4 lost the DMA-BUF fallback");
    const auto hatch = gtk.hatch(1);
    check(HatchRegistry::with_view(hatch, [&](auto view) {
        check(gtk4_view(view) == node, "GTK4 hatch resolved a different widget");
    }), "GTK4 hatch failed to acquire");

    gtk.set_gpu_view(1, nullptr);
    auto gl = std::make_shared<GpuViewHost>(std::make_unique<GtkRenderer>());
    gtk.set_gpu_view(2, gl, Gtk4GpuPresentation::GlArea);
    GtkWidget* canvas = gtk.native_widget(2);
    check(GTK_IS_DRAWING_AREA(canvas) && GTK_IS_GL_AREA(gtk_widget_get_next_sibling(canvas)),
          "GTK4 did not mount a GLArea in the Canvas");
    gtk.shutdown_native();
    check(!HatchRegistry::with_view(hatch, [](auto) {}) && !gl->take_frame(),
          "GTK4 shutdown left a hatch or renderer active");
}
#endif

} // namespace

int main() {
    test_render_thread();
    test_hatch();
    test_win32_layer_plan();
#ifdef __APPLE__
    @autoreleasepool { test_macos_composition(); test_macos_wake_lifecycle(); test_gpu_offscreen_replay(); }
#else
    test_gpu_offscreen_replay();
#endif
#if defined(KOVA_HAVE_GTK4)
    test_gtk4_composition();
#endif
}
