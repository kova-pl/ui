#include "kova/common/json.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/ui_host/gpui_embed.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <source_location>
#include <type_traits>

namespace {

using namespace kova::ui;
using namespace kova::ui_host;
using namespace kova::view_backend;
using kova::common::JsonReader;

static_assert(std::is_standard_layout_v<KovaGpuiPainter>);
static_assert(std::is_trivially_copyable_v<KovaGpuiTexture>);

void check(bool condition, std::source_location at = std::source_location::current()) {
    if (condition) return;
    std::cerr << at.file_name() << ':' << at.line() << ": check failed\n";
    std::exit(EXIT_FAILURE);
}

using View = std::unique_ptr<KovaGpuiView, decltype(&kova_gpui_view_destroy)>;

View new_view() {
    View view(kova_gpui_view_create(KOVA_GPUI_ABI_VERSION), kova_gpui_view_destroy);
    check(bool(view));
    return view;
}

int apply(KovaGpuiView* view, MountBatch batch) {
    return kova_gpui_view_apply(view, batch.bytes().data(), batch.bytes().size());
}

void create(FrameArena& frame, NodeId id, NodeId parent, PrimitiveKind primitive, Role role = Role::None,
            NodeId before = 0) {
    KovaMountOp op{.opcode = KOVA_MOUNT_CREATE_NODE, .node_id = id};
    op.payload.create.placement = {parent, before};
    op.payload.create.primitive = static_cast<uint8_t>(primitive);
    op.payload.create.role = static_cast<uint8_t>(role);
    frame.push(op);
}

void bounds(FrameArena& frame, NodeId id, Bounds rect, float border = 0) {
    KovaMountOp op{.opcode = KOVA_MOUNT_SET_BOUNDS, .node_id = id};
    op.payload.bounds = {rect, border};
    frame.push(op);
}

void composite(FrameArena& frame, NodeId id, Composite value) {
    KovaMountOp op{.opcode = KOVA_MOUNT_SET_COMPOSITE, .node_id = id};
    op.payload.composite = value;
    frame.push(op);
}

void paint(FrameArena& frame, NodeId id, Paint value) {
    KovaMountOp op{.opcode = KOVA_MOUNT_SET_PAINT, .node_id = id};
    op.payload.paint = value;
    frame.push(op);
}

void text(FrameArena& frame, NodeId id, std::string_view value) {
    KovaMountOp op{.opcode = KOVA_MOUNT_SET_TEXT, .node_id = id};
    op.payload.text = {frame.copy_string(value), 17, 15};
    frame.push(op);
}

struct Draw {
    char kind;
    KovaGpuiPaintContext geometry;
    uint32_t color = 0;
    std::string text;
    std::vector<CanvasOp> canvas;
    uint64_t texture = 0;
    float number = 0;
    uint32_t font = 0;
};

struct Recorder {
    std::vector<Draw> draws;
    KovaGpuiPainter painter() {
        return {this,
            [](void* ctx, const KovaGpuiPaintContext* geo, const Paint* paint, float border) {
                static_cast<Recorder*>(ctx)->draws.push_back({'b', *geo, paint->bg, {}, {}, 0, border});
            },
            [](void* ctx, const KovaGpuiPaintContext* geo, const CanvasOp* ops, size_t count) {
                static_cast<Recorder*>(ctx)->draws.push_back({'c', *geo, 0, {}, {ops, ops + count}});
            },
            [](void* ctx, const KovaGpuiPaintContext* geo, const GpuView* texture) {
                static_cast<Recorder*>(ctx)->draws.push_back({'g', *geo, texture->kind, {}, {}, texture->handle});
            },
            [](void* ctx, const KovaGpuiPaintContext* geo, const KovaGpuiText* text) {
                static_cast<Recorder*>(ctx)->draws.push_back({'t', *geo, text->rgba,
                    std::string(text->utf8, text->len), {}, 0, text->font_size, text->font_token});
            },
            [](void* ctx, Bounds bounds, const char* text, size_t len) {
                static_cast<Recorder*>(ctx)->draws.push_back({'a', {.bounds = bounds}, 0, std::string(text, len)});
            }
        };
    }

    void render(KovaGpuiView* view) {
        draws.clear();
        const auto p = painter();
        check(kova_gpui_view_paint(view, &p) == KOVA_GPUI_OK);
    }
};

void test_mount_and_paint() {
    check(kova_gpui_view_create(KOVA_GPUI_ABI_VERSION + 1) == nullptr);
    check(kova_gpui_view_apply(nullptr, nullptr, 0) == KOVA_GPUI_INVALID);
    auto view = new_view();
    check(kova_gpui_view_set_bounds(view.get(), {100, 50, 75, 60}) == KOVA_GPUI_OK);
    check(kova_gpui_view_set_bounds(view.get(), {0, 0, -1, 60}) == KOVA_GPUI_INVALID);

    FrameArena frame;
    create(frame, 1, 0, PrimitiveKind::View);
    bounds(frame, 1, {0, 0, 100, 80});
    paint(frame, 1, {.bg = 0x123456ff});
    create(frame, 2, 1, PrimitiveKind::Scroll);
    bounds(frame, 2, {10, 5, 40, 25});
    composite(frame, 2, {1, 0, 0, 1, 0, 0, 0.5f, 0, 5});
    create(frame, 3, 2, PrimitiveKind::Canvas);
    bounds(frame, 3, {0, 0, 60, 40}, 2);
    composite(frame, 3, {1, 0, 0, 1, 1, 0, 0.8f, 0, 0});
    create(frame, 4, 3, PrimitiveKind::Input, Role::TextBox);
    bounds(frame, 4, {2, 6, 40, 12});
    text(frame, 4, "Window text 界");
    paint(frame, 4, {.color = 0x00fe96ff});
    create(frame, 5, 2, PrimitiveKind::Overlay);
    bounds(frame, 5, {22, 6, 16, 10});
    text(frame, 5, "Overlay");
    create(frame, 6, 2, PrimitiveKind::Text);
    bounds(frame, 6, {22, 6, 20, 10});
    text(frame, 6, "In flow");
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_OK);
    const std::byte invalid_batch{0x00};
    check(kova_gpui_view_apply(view.get(), &invalid_batch, sizeof(invalid_batch)) == KOVA_GPUI_INVALID);

    std::array<CanvasOp, 2> ops{{
        {KOVA_GPUI_CANVAS_FILL_RECT, 0x2277ffff, {1, 2, 3, 4}, 0},
        {KOVA_GPUI_CANVAS_LINE, 0xba780aff, {10, 12, -5, 4}, 2},
    }};
    check(kova_gpui_view_set_canvas(view.get(), 3, ops.data(), ops.size()) == KOVA_GPUI_OK);
    check(kova_gpui_view_set_canvas(view.get(), 4, ops.data(), ops.size()) == KOVA_GPUI_INVALID);
    ops[0].kind = 99;
    check(kova_gpui_view_set_canvas(view.get(), 3, ops.data(), ops.size()) == KOVA_GPUI_INVALID);

    int refs = 0;
    const GpuView texture{0x1122445566778899, KOVA_GPUI_TEXTURE_CV_PIXEL_BUFFER, 120, 80, &refs,
                          [](void* p) { ++*static_cast<int*>(p); },
                          [](void* p) { --*static_cast<int*>(p); }};
    check(kova_gpui_view_set_texture(view.get(), 3, &texture) == KOVA_GPUI_OK);
    check(refs == 1);
    auto invalid_texture = texture;
    invalid_texture.release = nullptr;
    check(kova_gpui_view_set_texture(view.get(), 3, &invalid_texture) == KOVA_GPUI_INVALID);
    check(refs == 1);

    Recorder recorder;
    recorder.render(view.get());
    std::string order;
    for (const auto& draw : recorder.draws) order += draw.kind;
    check(order == "bbcgttt");
    const auto& root = recorder.draws[0];
    check(root.geometry.bounds == Bounds{100, 50, 100, 80});
    check(root.geometry.clip == Bounds{100, 50, 75, 60} && root.color == 0x123456ff);
    const auto& canvas_box = recorder.draws[1];
    check(canvas_box.geometry.bounds == Bounds{111, 50, 60, 40} && canvas_box.number == 2);
    check(canvas_box.geometry.clip == Bounds{110, 55, 40, 25});
    check(std::abs(canvas_box.geometry.transform.opacity - 0.4f) < 0.001f);
    check(recorder.draws[2].canvas.size() == 2 && recorder.draws[2].canvas[0].kind == KOVA_GPUI_CANVAS_FILL_RECT);
    check(recorder.draws[2].canvas[1].rect.w == -5);
    check(recorder.draws[3].texture == texture.handle && recorder.draws[3].color == texture.kind);
    const auto& label = recorder.draws[4];
    check(label.geometry.bounds == Bounds{113, 56, 40, 12} && label.geometry.local_bounds == Bounds{0, 0, 40, 12});
    check(label.text == "Window text 界" && label.color == 0x00fe96ff && label.number == 15 && label.font == 17);
    check(recorder.draws[5].text == "In flow" && recorder.draws[6].text == "Overlay");

    auto& surface = gpui_embed_surface(*view);
    check(surface.hit_test(140, 58) == 5 && surface.hit_test(151, 58) == 1);
    check(surface.hit_test(171, 55) == 1 && surface.hit_test(175, 55) == 0);
    check(surface.hit_test(114, 57) == 4 && surface.hit_test(114, 54) == 1);

    // Both property and topology batches preserve the last committed frame
    // when a later operation fails.
    text(frame, 4, "Invalid partial write");
    bounds(frame, 6, {0, 0, -1, 15});
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_INVALID);
    recorder.render(view.get());
    check(recorder.draws[4].text == "Window text 界");
    frame.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 3});
    create(frame, 7, 2, PrimitiveKind::Text, Role::None, 999);
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_INVALID && refs == 1);
    check(surface.hit_test(114, 57) == 4);

    KovaMountOp move{.opcode = KOVA_MOUNT_MOVE_NODE, .node_id = 6};
    move.payload.move = {2, 3};
    frame.push(move);
    text(frame, 4, "Differential frame");
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_OK);
    recorder.render(view.get());
    check(recorder.draws[1].text == "In flow" && recorder.draws[5].text == "Differential frame");
    check(recorder.draws.back().text == "Overlay" && refs == 1);

    check(kova_gpui_view_set_texture(view.get(), 3, nullptr) == KOVA_GPUI_OK && refs == 0);
    check(kova_gpui_view_set_texture(view.get(), 3, &texture) == KOVA_GPUI_OK && refs == 1);
    check(kova_gpui_view_set_canvas(view.get(), 3, nullptr, 0) == KOVA_GPUI_OK);
    recorder.render(view.get());
    check(std::ranges::none_of(recorder.draws, [](const Draw& draw) { return draw.kind == 'c'; }));
    frame.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 3});
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_OK && refs == 0);
    check(surface.hit_test(114, 57) == 2);
}

void test_input() {
    auto view = new_view();
    auto& surface = gpui_embed_surface(*view);
    check(kova_gpui_view_set_bounds(view.get(), {20, 30, 70, 70}) == KOVA_GPUI_OK);

    FrameArena frame;
    create(frame, 1, 0, PrimitiveKind::View);
    bounds(frame, 1, {0, 0, 70, 70});
    create(frame, 2, 1, PrimitiveKind::Input);
    bounds(frame, 2, {15, 20, 20, 10});
    // Shear so the enclosing AABB contains points outside the actual control.
    composite(frame, 2, {1, 0, 1, 1, 0, 0, 1, 0, 0});
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_OK);
    check(surface.hit_test(36, 59) == 1);
    check(surface.hit_test(43, 54) == 2);

    struct InputLog {
        std::vector<uint32_t> pointer_kinds, key_kinds;
        std::vector<NodeId> nodes;
        std::pair<float, float> local, wheel;
        std::string key, text;
        uint32_t modifiers = 0;
    } log;
    const KovaGpuiInput input{&log,
        [](void* ctx, NodeId node, const KovaGpuiPointerEvent* event, float x, float y) -> int {
            auto& log = *static_cast<InputLog*>(ctx);
            log.pointer_kinds.push_back(event->kind);
            log.nodes.push_back(node);
            log.local = {x, y};
            log.wheel = {event->dx, event->dy};
            log.modifiers = event->modifiers;
            return node == 2;
        },
        [](void* ctx, NodeId node, const KovaGpuiKeyEvent* event) -> int {
            auto& log = *static_cast<InputLog*>(ctx);
            log.key_kinds.push_back(event->kind);
            log.nodes.push_back(node);
            log.key.assign(event->key ? event->key : "", event->key_len);
            log.text.assign(event->text ? event->text : "", event->text_len);
            log.modifiers = event->modifiers;
            return event->kind != KOVA_GPUI_KEY_UP;
        }
    };
    check(kova_gpui_view_set_input(view.get(), &input) == KOVA_GPUI_OK);
    KovaGpuiPointerEvent pointer{.kind = KOVA_GPUI_POINTER_DOWN, .pointer_id = 42, .button = 1,
                                .modifiers = KOVA_GPUI_MOD_SHIFT, .x = 43, .y = 54, .click_count = 2};
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_OK);
    check(log.nodes == std::vector<NodeId>{2} && log.local == std::pair{4.f, 4.f});
    check(log.modifiers == KOVA_GPUI_MOD_SHIFT && kova_gpui_view_focused_node(view.get()) == 2);

    pointer.kind = KOVA_GPUI_POINTER_MOVE;
    pointer.x = 300;
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_OK);
    check(log.nodes.back() == 2 && log.local.first == 261.f);
    pointer.kind = KOVA_GPUI_POINTER_UP;
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_OK);
    pointer.kind = KOVA_GPUI_POINTER_MOVE;
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_UNHANDLED);
    check(log.pointer_kinds.size() == 3);
    pointer = {.kind = KOVA_GPUI_POINTER_WHEEL, .x = 43, .y = 54, .dx = -4, .dy = 8};
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_OK);
    check(log.pointer_kinds.back() == KOVA_GPUI_POINTER_WHEEL && log.wheel == std::pair{-4.f, 8.f});
    pointer.x = std::numeric_limits<float>::quiet_NaN();
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_INVALID);

    KovaGpuiKeyEvent key{.kind = KOVA_GPUI_KEY_DOWN, .modifiers = KOVA_GPUI_MOD_CONTROL,
                        .key = "enter", .key_len = 5, .repeat = true};
    check(kova_gpui_view_key(view.get(), &key) == KOVA_GPUI_OK && log.key == "enter");
    key.kind = KOVA_GPUI_KEY_UP;
    check(kova_gpui_view_key(view.get(), &key) == KOVA_GPUI_UNHANDLED && log.key_kinds.size() == 2);
    const std::string ime = "编组";
    key = {.kind = KOVA_GPUI_IME_PREEDIT, .text = ime.data(), .text_len = ime.size()};
    check(kova_gpui_view_key(view.get(), &key) == KOVA_GPUI_OK && log.text == ime);
    key.kind = KOVA_GPUI_IME_COMMIT;
    check(kova_gpui_view_key(view.get(), &key) == KOVA_GPUI_OK && log.key_kinds.back() == KOVA_GPUI_IME_COMMIT);
    key.text = nullptr;
    check(kova_gpui_view_key(view.get(), &key) == KOVA_GPUI_INVALID);

    frame.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 1});
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_OK);
    check(kova_gpui_view_focused_node(view.get()) == 0);
    key.text = ime.data();
    check(kova_gpui_view_key(view.get(), &key) == KOVA_GPUI_UNHANDLED);
}

void test_texture_retain_reentrancy() {
    auto view = new_view();
    auto& surface = gpui_embed_surface(*view);
    check(kova_gpui_view_set_bounds(view.get(), {0, 0, 80, 60}) == KOVA_GPUI_OK);
    FrameArena frame;
    create(frame, 1, 0, PrimitiveKind::View);
    bounds(frame, 1, {0, 0, 60, 40});
    create(frame, 2, 1, PrimitiveKind::Image);
    bounds(frame, 2, {5, 5, 20, 20});
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_OK);

    FrameArena replace;
    replace.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 2});
    create(replace, 2, 1, PrimitiveKind::Image);
    bounds(replace, 2, {20, 5, 20, 20});
    (void)replace.seal();
    struct RetainContext {
        GpuiEmbedSurface* surface;
        FrameArena* frame;
        int refs = 0;
    } retained{&surface, &replace};
    const GpuView texture{0x1122334455667788, KOVA_GPUI_TEXTURE_CV_PIXEL_BUFFER, 40, 40, &retained,
                          [](void* p) {
                              auto& context = *static_cast<RetainContext*>(p);
                              ++context.refs;
                              context.surface->apply(context.frame->last_batch());
                          },
                          [](void* p) { --static_cast<RetainContext*>(p)->refs; }};
    check(kova_gpui_view_set_texture(view.get(), 2, &texture) == KOVA_GPUI_OK);
    check(retained.refs == 0);

    Recorder recorder;
    recorder.render(view.get());
    check(std::ranges::none_of(recorder.draws, [](const Draw& draw) { return draw.kind == 'g'; }));
    check(surface.hit_test(25, 10) == 2);
}

void test_pointer_capture_cancel() {
    auto view = new_view();
    auto& surface = gpui_embed_surface(*view);
    check(kova_gpui_view_set_bounds(view.get(), {0, 0, 100, 100}) == KOVA_GPUI_OK);
    FrameArena frame;
    create(frame, 1, 0, PrimitiveKind::View);
    bounds(frame, 1, {0, 0, 100, 100});
    create(frame, 2, 1, PrimitiveKind::Input);
    bounds(frame, 2, {10, 10, 20, 20});
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_OK);

    struct InputLog {
        std::vector<uint32_t> kinds;
        std::vector<NodeId> nodes;
        std::pair<float, float> local;
    } log;
    const KovaGpuiInput input{&log,
        [](void* ctx, NodeId node, const KovaGpuiPointerEvent* event, float x, float y) -> int {
            auto& log = *static_cast<InputLog*>(ctx);
            log.kinds.push_back(event->kind);
            log.nodes.push_back(node);
            log.local = {x, y};
            return node == 2;
        },
        nullptr};
    check(kova_gpui_view_set_input(view.get(), &input) == KOVA_GPUI_OK);

    KovaGpuiPointerEvent pointer{.kind = KOVA_GPUI_POINTER_DOWN, .pointer_id = 7, .button = 1, .x = 15, .y = 15};
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_OK);
    FrameArena hide;
    composite(hide, 2, {1, 0, 0, 1, 0, 0, 0, 0, 0});
    check(apply(view.get(), hide.seal()) == KOVA_GPUI_OK);

    pointer = {.kind = KOVA_GPUI_POINTER_UP, .pointer_id = 7, .button = 1, .x = 80, .y = 70};
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_OK);
    check(log.kinds == std::vector<uint32_t>{KOVA_GPUI_POINTER_DOWN, KOVA_GPUI_POINTER_CANCEL});
    check(log.nodes == std::vector<NodeId>{2, 2} && log.local == std::pair{70.f, 60.f});
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_UNHANDLED);
}

void test_pointer_capture_retirement() {
    auto view = new_view();
    auto& surface = gpui_embed_surface(*view);
    check(kova_gpui_view_set_bounds(view.get(), {0, 0, 100, 100}) == KOVA_GPUI_OK);
    FrameArena frame;
    create(frame, 1, 0, PrimitiveKind::View);
    bounds(frame, 1, {0, 0, 100, 100});
    create(frame, 2, 1, PrimitiveKind::Input);
    bounds(frame, 2, {10, 10, 20, 20});
    create(frame, 3, 1, PrimitiveKind::Input);
    bounds(frame, 3, {60, 60, 30, 30});
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_OK);

    struct InputLog {
        std::vector<uint32_t> kinds;
        std::vector<NodeId> nodes;
        std::pair<float, float> local;
    } log;
    const KovaGpuiInput input{&log,
        [](void* ctx, NodeId node, const KovaGpuiPointerEvent* event, float x, float y) -> int {
            auto& log = *static_cast<InputLog*>(ctx);
            log.kinds.push_back(event->kind);
            log.nodes.push_back(node);
            log.local = {x, y};
            return true;
        },
        nullptr};
    check(kova_gpui_view_set_input(view.get(), &input) == KOVA_GPUI_OK);

    KovaGpuiPointerEvent pointer{.kind = KOVA_GPUI_POINTER_DOWN, .pointer_id = 9, .button = 1, .x = 15, .y = 15};
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_OK);
    FrameArena remove;
    remove.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 2});
    check(apply(view.get(), remove.seal()) == KOVA_GPUI_OK);
    check(log.kinds == std::vector<uint32_t>{KOVA_GPUI_POINTER_DOWN, KOVA_GPUI_POINTER_CANCEL});
    check(log.nodes == std::vector<NodeId>{2, 2} && log.local == std::pair{5.f, 5.f});

    pointer = {.kind = KOVA_GPUI_POINTER_UP, .pointer_id = 9, .button = 1, .x = 70, .y = 70};
    check(kova_gpui_view_pointer(view.get(), &pointer) == KOVA_GPUI_OK);
    check(log.kinds.size() == 2 && log.nodes.size() == 2);
}

ViewHirUnit view_fixture() {
    ViewHirUnit view;
    view.view_id = 142;
    view.module = "settings";
    view.fn_name = "panel";
    view.target_abi_id = 65536 + sizeof(void*);
    const auto label = [](std::string text) {
        return PropertyWrite{PropertyId::Text, DirtyTier::DIRTY_LAYOUT,
                             {CodecId::GermanString24, 0, std::move(text)}};
    };
    view.templates = {{1, {
        {.structural_slot_id = 1, .children = {{ChildKind::Node, 1}, {ChildKind::Node, 2}, {ChildKind::Node, 3}}},
        {.structural_slot_id = 2, .primitive = PrimitiveKind::Input, .props = {label("Human draft")}},
        {.structural_slot_id = 3, .primitive = PrimitiveKind::Text, .props = {label("Alerts")}},
        {.structural_slot_id = 4, .primitive = PrimitiveKind::Text, .props = {label("Token")}},
    }}};
    view.callback_imports = {{1, 1, CallbackRole::AgentActionEntry, true, "set_value"}};
    view.agent_descriptors = {
        {.template_id = 1, .structural_slot_id = 1, .component_kind = "section", .label = "Notifications",
         .origin = AgentValueOrigin::Public, .agent_flags = FLAG_REVEALS_CHILDREN},
        {.template_id = 1, .structural_slot_id = 3, .component_kind = "switch", .label = "Alerts",
         .section_chain = {"Notifications"}, .value_domain = {AgentDomainKind::Bool},
         .policy_kind = AgentPolicy::Confirm, .confirmation_prompt = "Change alert settings?",
         .origin = AgentValueOrigin::Public, .actions = {{"set_value", 0, {CodecId::Bool}}}},
        {.template_id = 1, .structural_slot_id = 4, .component_kind = "input", .label = "Token",
         .value_domain = {AgentDomainKind::Text}, .policy_kind = AgentPolicy::Secret,
         .origin = AgentValueOrigin::Sensitive}
    };
    return view;
}

void test_stale_agent_bindings() {
    const auto unit = view_fixture();
    const auto hir = serialize_view_hir_json(unit);
    const auto sidecar = generate_view_hir_agent_sidecar(hir);
    auto view = new_view();
    auto& surface = gpui_embed_surface(*view);
    check(kova_gpui_view_set_bounds(view.get(), {0, 0, 100, 100}) == KOVA_GPUI_OK);
    FrameArena frame;
    create(frame, 1, 0, PrimitiveKind::View);
    bounds(frame, 1, {0, 0, 100, 100});
    create(frame, 2, 1, PrimitiveKind::View);
    bounds(frame, 2, {10, 10, 20, 20});
    create(frame, 3, 1, PrimitiveKind::Input);
    bounds(frame, 3, {60, 60, 30, 30});
    check(apply(view.get(), frame.seal()) == KOVA_GPUI_OK);

    auto& bridge = surface.install_agent_bridge(hir, sidecar);
    const auto parent = surface.mount_agent_node(2, {.template_id = 1, .structural_slot_id = 1, .key = "parent",
        .read = [] { return AgentState{.is_open = true}; }});
    const auto child = surface.mount_agent_node(3, {.template_id = 1, .structural_slot_id = 3,
        .parent = parent, .key = "child", .read = [] { return AgentState{.is_open = true}; }});

    FrameArena remove;
    remove.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 2});
    check(apply(view.get(), remove.seal()) == KOVA_GPUI_OK);
    check(!bridge.is_live(parent) && !bridge.is_live(child));

    std::optional<AgentHandle> remounted;
    try {
        remounted = surface.mount_agent_node(3, {.template_id = 1, .structural_slot_id = 1, .key = "remounted",
            .read = [] { return AgentState{.is_open = true}; }});
    } catch (...) {}
    check(remounted.has_value());
}

struct Controller {
    bool open = false, enabled = false;
    uint64_t version = 0;

    AgentMount container() {
        return {.template_id = 1, .structural_slot_id = 1,
            .read = [this] { return AgentState{.is_open = open}; },
            .disclose = [this](const AgentInvocation& call) -> std::function<void()> {
                check(call.reveal && call.change.source == ChangeSource::Agent);
                open = true;
                return [this] { open = false; };
            }};
    }

    AgentMount alerts(AgentHandle parent) {
        return {.template_id = 1, .structural_slot_id = 3, .parent = parent,
            .read = [this] { return AgentState{.value = Literal{CodecId::Bool, enabled}, .version = version}; },
            .dispatch = [this](const AgentInvocation& call, std::stop_token) {
                check(call.callback_import == 0 && call.expected_version == version && call.args.size() == 1);
                enabled = call.args.front().bits != 0;
                ++version;
                return AgentDispatch{.committed = true};
            }};
    }

    static AgentMount token(AgentHandle parent) {
        return {.template_id = 1, .structural_slot_id = 4, .parent = parent, .read = [] {
            return AgentState{.value = Literal{CodecId::GermanString24, 0, "api-seed"}, .is_set = true};
        }};
    }
};

void test_agent_conformance() {
    const auto unit = view_fixture();
    const auto hir = serialize_view_hir_json(unit);
    const auto sidecar = generate_view_hir_agent_sidecar(hir);
    auto view = new_view();
    auto& surface = gpui_embed_surface(*view);
    SimWindow window({140, 80});
    window.mount_view_hir(unit);
    surface.set_bounds({12, 14, 140, 80});
    check(apply(view.get(), window.last_batch()) == KOVA_GPUI_OK);

    const auto root_node = window.layout().root();
    const auto editor = window.layout().node(root_node).first_child;
    const auto alerts = window.layout().node(editor).next_sibling;
    const auto token = window.layout().node(alerts).next_sibling;
    check(kova_gpui_view_focus(view.get(), editor) == KOVA_GPUI_OK);

    Recorder recorder;
    bool allow_change = false;
    int ghost_banners = 0;
    const auto decision = [&](const AgentInvocation& call) {
        return call.reveal || allow_change ? AgentDecision::Allow : AgentDecision::Deny;
    };
    auto& bridge = surface.install_agent_bridge(hir, sidecar, {.allow = [&](
        const AgentInvocation& call, std::string_view prompt, AgentHost::Time, std::stop_token) {
        check(surface.focused_node() == editor);
        recorder.render(view.get());
        check(recorder.draws.back().kind == 'a' && recorder.draws.back().geometry.bounds == surface.bounds());
        check(recorder.draws.back().text == (call.reveal ? "Open this section?" : prompt));
        check(std::ranges::any_of(recorder.draws, [](const Draw& draw) { return draw.text == "Human draft"; }));
        ++ghost_banners;
        return decision(call);
    }});
    window.attach_agent(hir, sidecar, {.allow = [&](const AgentInvocation& call, std::string_view,
                                                   AgentHost::Time, std::stop_token) { return decision(call); }});
    Controller gpui, sim;
    const auto gpui_parent = surface.mount_agent_node(root_node, gpui.container());
    const auto sim_parent = window.mount_agent(sim.container());
    surface.mount_agent_node(alerts, gpui.alerts(gpui_parent));
    surface.mount_agent_node(token, gpui.token(gpui_parent));
    window.mount_agent(sim.alerts(sim_parent));
    window.mount_agent(sim.token(sim_parent));

    const KovaGpuiJsonSink sink = [](void* p, const char* json, size_t len) {
        static_cast<std::string*>(p)->assign(json, len);
    };
    std::string json;
    const auto snapshot = [&] {
        check(kova_gpui_view_snapshot(view.get(), sink, &json) == KOVA_GPUI_OK);
        check(json == window.snapshot());
    };
    const auto act = [&](const std::string& request) {
        check(kova_gpui_view_act(view.get(), request.data(), request.size(), sink, &json) == KOVA_GPUI_OK);
        check(json == window.act(request));
        check(surface.focused_node() == editor);
        recorder.render(view.get());
        check(std::ranges::none_of(recorder.draws, [](const Draw& draw) { return draw.kind == 'a'; }));
    };

    snapshot();
    check(json.find("\"closed\"") != std::string::npos);
    act(R"({"steps":[{"ref":"Alerts","action":"set_value","args":["invalid"]}]})");
    check(JsonReader(json).read().at("failed_step").at("code").text() == "invalid_structure" && ghost_banners == 0);
    const std::string request = R"({"steps":[{"ref":"Alerts","action":"set_value","args":[true]}]})";
    act(request);
    check(!gpui.open && !sim.open && !gpui.enabled && !sim.enabled && ghost_banners == 2);
    check(JsonReader(json).read().at("failed_step").at("code").text() == "approval_denied");
    allow_change = true;
    act(request);
    check(gpui.open && sim.open && gpui.enabled && sim.enabled && ghost_banners == 4);
    check(JsonReader(json).read().at("ok").flag());
    check(bridge.history() == window.history());

    constexpr std::string_view query = R"({"text":"token","kind":"input"})";
    check(kova_gpui_view_query(view.get(), query.data(), query.size(), sink, &json) == KOVA_GPUI_OK);
    check(json == window.query(query) && json.find("[redacted]") != std::string::npos &&
          json.find("api-seed") == std::string::npos);
    check(bridge.undo_source(UndoSource::Agent) == window.undo_source(UndoSource::Agent));
    check(!gpui.enabled && !sim.enabled && bridge.history() == window.history());
    snapshot();
    const auto parsed = JsonReader(json).read();
    const auto entry = std::ranges::find_if(parsed.items(), [](const auto& node) {
        return node.at("label").text() == "Alerts";
    });
    check(entry != parsed.items().end());
    const auto ref = entry->at("ref").text();

    FrameArena remove;
    remove.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = alerts});
    surface.apply(remove.seal());
    const auto stale = bridge.act(R"({"steps":[{"ref":")" + ref + R"(","action":"set_value","args":[true]}]})");
    check(JsonReader(stale).read().at("failed_step").at("code").text() == "stale_ref");
    check(surface.focused_node() == editor);
}

void test_text_spans_wire() {
    SimWindow window({320, 80});
    const auto text_id = window.create_node(kNoNode, {
        .primitive = PrimitiveKind::Text,
        .style = {.width = 300, .height = 24, .paint = {.color = 0x172033ff}},
        .text = "let alpha = 42;",
    });
    const std::array<TextSpanRun, 2> runs{{
        {0, 3, 0x8125b0ff, 0, 0},
        {4, 9, 0x0b6bcbff, 0xcfe3ffff, 1},
    }};
    window.set_text_spans(text_id, runs);
    const auto batch = window.commit();

    GpuiEmbedSurface surface;
    surface.set_bounds({0, 0, 320, 80});
    surface.apply(batch);

    std::vector<KovaMountTextSpanRun> observed;
    std::string observed_text;
    KovaGpuiPainter painter{};
    struct Capture {
        std::vector<KovaMountTextSpanRun>& runs;
        std::string& text;
    } cap{observed, observed_text};
    painter.context = &cap;
    painter.text = [](void* ctx, const KovaGpuiPaintContext*, const KovaGpuiText* t) {
        auto* c = static_cast<Capture*>(ctx);
        c->text.assign(t->utf8, t->len);
        c->runs.assign(t->spans, t->spans + t->span_count);
    };
    surface.paint(painter);
    check(observed_text == "let alpha = 42;");
    check(observed.size() == 2 && observed[0] == runs[0] && observed[1] == runs[1]);

    // Clearing spans emits SetTextSpans(count=0) and clears host spans.
    window.set_text_spans(text_id, {});
    surface.apply(window.commit());
    observed.clear();
    surface.paint(painter);
    check(observed.empty());
}

void test_csr_spatial_grid_and_extreme_ids() {
    SimWindow window({640, 640});
    const auto root = window.create_node(kNoNode, {
        .primitive = PrimitiveKind::View,
        .style = {.width = 640, .height = 640, .direction = Direction::Column},
    });
    std::vector<NodeId> cells;
    cells.reserve(1024);
    for (int r = 0; r < 32; ++r) {
        const auto row = window.create_node(root, {
            .primitive = PrimitiveKind::View,
            .style = {.width = 640, .height = 20, .direction = Direction::Row},
        });
        for (int c = 0; c < 32; ++c) {
            cells.push_back(window.create_node(row, {
                .primitive = PrimitiveKind::View,
                .style = {.width = 20, .height = 20},
            }));
        }
    }
    const auto overlay = window.create_node(root, {
        .primitive = PrimitiveKind::Overlay,
        .style = {.width = 40, .height = 40, .overlay_x = 100, .overlay_y = 100},
    });

    GpuiEmbedSurface surface;
    surface.set_bounds({0, 0, 640, 640});
    surface.apply(window.commit());

    // Overlay supersedes underlying grid cells inside [100, 140) x [100, 140).
    check(surface.hit_test(115, 115) == overlay);
    // Exact cell lookup across all 1024 tiles outside the overlay.
    for (int r = 0; r < 32; ++r) {
        for (int c = 0; c < 32; ++c) {
            const float px = c * 20.0f + 10.0f;
            const float py = r * 20.0f + 10.0f;
            if (px >= 100.0f && px < 140.0f && py >= 100.0f && py < 140.0f) continue;
            check(surface.hit_test(px, py) == cells[size_t(r * 32 + c)]);
        }
    }
    check(surface.hit_test(-1.0f, 10.0f) == kNoNode);
    check(surface.hit_test(640.5f, 10.0f) == kNoNode);

    // Extreme synthetic NodeId exercises HostNodeTable sparse fallback cleanly.
    GpuiEmbedSurface sparse_surface;
    sparse_surface.set_bounds({0, 0, 200, 100});
    FrameArena arena;
    constexpr NodeId extreme_id = 0x7f001234u;
    create(arena, extreme_id, kNoNode, PrimitiveKind::View, Role::Button);
    bounds(arena, extreme_id, {10, 10, 80, 40});
    sparse_surface.apply(arena.seal());
    check(sparse_surface.hit_test(25, 25) == extreme_id);
}

} // namespace

int main() {
    test_mount_and_paint();
    test_input();
    test_texture_retain_reentrancy();
    test_pointer_capture_cancel();
    test_pointer_capture_retirement();
    test_stale_agent_bindings();
    test_agent_conformance();
    test_text_spans_wire();
    test_csr_spatial_grid_and_extreme_ids();
}
