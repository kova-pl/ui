#pragma once
#include "kova/pal/kova_window_shell.h"
#include "kova/pal/kova_scene_pal.h"
#include <string_view>

namespace kova::ui_host::shell {
constexpr ui::NodeId canvas = 1;

void generic_layout(ui::FrameArena&, float, float, bool, const uint8_t*, size_t);

// Keep canvas identity stable across layout changes (GPU and IME bindings).
template<class Host>
void layout(Host& host, float width, float height, bool create_canvas) {
    ui::FrameArena arena(4096);
    if (create_canvas) {
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_CREATE_NODE;
        op.node_id = canvas;
        op.payload.create.placement = {0, 0};
        op.payload.create.name = arena.copy_string("Framebuffer");
        op.payload.create.primitive = uint8_t(ui::PrimitiveKind::Canvas);
        op.payload.create.role = uint8_t(ui::Role::Group);
        arena.push(op);
    }
    KovaMountOp bounds{};
    bounds.node_id = canvas;
    bounds.opcode = KOVA_MOUNT_SET_BOUNDS;
    bounds.payload.bounds.rect = {0, 0, width, height};
    arena.push(bounds);
    host.apply(arena.seal());
}
} // namespace kova::ui_host::shell
