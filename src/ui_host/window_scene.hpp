#pragma once
#include "kova/pal/kova_window_shell.h"
#include "kova/pal/kova_scene_pal.h"
#include <algorithm>
#include <string_view>

namespace kova::ui_host::shell {
constexpr ui::NodeId canvas = 1;

// Keep canvas identity stable across layout changes (GPU and IME bindings).
template<class Host>
void layout(Host& host, float width, float height, const kova_win_chrome_state_c_t* chrome,
            bool create_canvas, bool create_chrome) {
    ui::FrameArena arena(4096);
    const float top = chrome ? std::clamp(chrome->titlebar_h, 0.f, height) : 0;
    const float side = chrome && chrome->drawer_open ? std::clamp(chrome->drawer_w, 0.f, width) : 0;
    const bool dark = !chrome || chrome->is_dark;
    auto node = [&](uint32_t id, const char* name, ui::Rect rect, const uint8_t* label, size_t len) {
        const bool surface = id == canvas;
        if (surface ? create_canvas : create_chrome) {
            KovaMountOp op{};
            op.opcode = KOVA_MOUNT_CREATE_NODE;
            op.node_id = id;
            op.payload.create.placement = {0, 0};
            op.payload.create.name = arena.copy_string(name);
            op.payload.create.primitive = uint8_t(surface ? ui::PrimitiveKind::Canvas : ui::PrimitiveKind::Text);
            op.payload.create.role = uint8_t(surface ? ui::Role::Group : ui::Role::Text);
            arena.push(op);
        }
        KovaMountOp bounds{};
        bounds.node_id = id;
        bounds.opcode = KOVA_MOUNT_SET_BOUNDS;
        bounds.payload.bounds.rect = rect;
        arena.push(bounds);
        if (surface) return;
        KovaMountOp paint{};
        paint.node_id = id;
        paint.opcode = KOVA_MOUNT_SET_PAINT;
        paint.payload.paint = {dark ? 0x171d29ffu : 0xe9eef5ffu, dark ? 0xffffffffu : 0x10141dffu};
        arena.push(paint);
        KovaMountOp text{};
        text.node_id = id;
        text.opcode = KOVA_MOUNT_SET_TEXT;
        text.payload.text.text = arena.copy_string(label ?
            std::string_view(reinterpret_cast<const char*>(label), len) : std::string_view{});
        text.payload.text.font_size = 14;
        arena.push(text);
    };
    node(canvas, "Framebuffer", {0, top, width-side, height-top}, nullptr, 0);
    if (chrome) {
        node(2, "Tab", {0,0,width*.5f,top}, chrome->tab_utf8, chrome->tab_len);
        node(3, "Status", {width*.5f,0,width*.5f,top}, chrome->badge_utf8, chrome->badge_len);
        node(4, "Drawer", {width-side,top,side,height-top}, chrome->drawer_open ? chrome->drawer_body_utf8 : nullptr, chrome->drawer_body_len);
        node(5, "Palette", {0,0,width,chrome->palette_open ? top : 0}, chrome->palette_open ? chrome->palette_query_utf8 : nullptr, chrome->palette_query_len);
    }
    host.apply(arena.seal());
}
} // namespace kova::ui_host::shell
