#pragma once
#include "kova/pal/kova_scene_pal.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { KOVA_GPUI_ABI_VERSION = 1, KOVA_GPUI_OK = 0, KOVA_GPUI_UNHANDLED = 1, KOVA_GPUI_INVALID = -1, KOVA_GPUI_ERROR = -2 };
typedef struct KovaGpuiView KovaGpuiView;
typedef struct KovaGpuiPaintContext {
    uint32_t node;
    KovaUiRect bounds, clip, local_bounds;
    KovaMountComposite transform;
} KovaGpuiPaintContext;
enum { KOVA_GPUI_CANVAS_FILL_RECT = 0, KOVA_GPUI_CANVAS_STROKE_RECT = 1, KOVA_GPUI_CANVAS_LINE = 2, KOVA_GPUI_CANVAS_FILL_ELLIPSE = 3 };
typedef struct KovaGpuiCanvasOp { uint32_t kind, rgba; KovaUiRect rect; float stroke_width; } KovaGpuiCanvasOp;
enum { KOVA_GPUI_TEXTURE_HOST = 0, KOVA_GPUI_TEXTURE_CV_PIXEL_BUFFER = 1, KOVA_GPUI_TEXTURE_DXGI = 2, KOVA_GPUI_TEXTURE_DMABUF = 3, KOVA_GPUI_TEXTURE_WGPU = 4 };
typedef struct KovaGpuiTexture {
    uint64_t handle; uint32_t kind, width, height;
    void* owner; void (*retain)(void* owner); void (*release)(void* owner);
} KovaGpuiTexture;
typedef struct KovaGpuiText {
    const char* utf8; size_t len; uint32_t font_token; float font_size; uint32_t rgba;
    const KovaMountTextSpanRun* spans; size_t span_count;
} KovaGpuiText;
typedef struct KovaGpuiPainter {
    void* context;
    void (*box)(void*, const KovaGpuiPaintContext*, const KovaMountPaint*, float border_width);
    void (*canvas)(void*, const KovaGpuiPaintContext*, const KovaGpuiCanvasOp*, size_t);
    void (*texture)(void*, const KovaGpuiPaintContext*, const KovaGpuiTexture*);
    void (*text)(void*, const KovaGpuiPaintContext*, const KovaGpuiText*);
    void (*approval)(void*, KovaUiRect element_bounds, const char* prompt, size_t len);
} KovaGpuiPainter;
enum { KOVA_GPUI_POINTER_DOWN = 0, KOVA_GPUI_POINTER_UP = 1, KOVA_GPUI_POINTER_MOVE = 2, KOVA_GPUI_POINTER_WHEEL = 3, KOVA_GPUI_POINTER_CANCEL = 4 };
enum { KOVA_GPUI_MOD_SHIFT = 1, KOVA_GPUI_MOD_CONTROL = 2, KOVA_GPUI_MOD_ALT = 4, KOVA_GPUI_MOD_PLATFORM = 8 };
typedef struct KovaGpuiPointerEvent {
    uint32_t kind, pointer_id, button, modifiers;
    float x, y, dx, dy; uint32_t click_count;
} KovaGpuiPointerEvent;
enum { KOVA_GPUI_KEY_DOWN = 0, KOVA_GPUI_KEY_UP = 1, KOVA_GPUI_KEY_TEXT = 2, KOVA_GPUI_IME_PREEDIT = 3, KOVA_GPUI_IME_COMMIT = 4 };
typedef struct KovaGpuiKeyEvent {
    uint32_t kind, modifiers;
    const char* key; size_t key_len;
    const char* text; size_t text_len;
    uint8_t repeat;
} KovaGpuiKeyEvent;
typedef struct KovaGpuiInput {
    void* context;
    int (*pointer)(void*, uint32_t node, const KovaGpuiPointerEvent*, float local_x, float local_y);
    int (*key)(void*, uint32_t node, const KovaGpuiKeyEvent*);
} KovaGpuiInput;
typedef void (*KovaGpuiJsonSink)(void* context, const char* json, size_t len);
KovaGpuiView* kova_gpui_view_create(uint32_t abi_version);
void kova_gpui_view_destroy(KovaGpuiView* view);
int kova_gpui_view_set_bounds(KovaGpuiView* view, KovaUiRect bounds);
int kova_gpui_view_apply(KovaGpuiView* view, const void* mount_batch, size_t len);
int kova_gpui_view_set_canvas(KovaGpuiView* view, uint32_t node, const KovaGpuiCanvasOp* ops, size_t count);
int kova_gpui_view_set_texture(KovaGpuiView* view, uint32_t node, const KovaGpuiTexture* texture);
int kova_gpui_view_paint(KovaGpuiView* view, const KovaGpuiPainter* painter);
int kova_gpui_view_set_input(KovaGpuiView* view, const KovaGpuiInput* input);
int kova_gpui_view_focus(KovaGpuiView* view, uint32_t node);
uint32_t kova_gpui_view_focused_node(const KovaGpuiView* view);
int kova_gpui_view_pointer(KovaGpuiView* view, const KovaGpuiPointerEvent* event);
int kova_gpui_view_key(KovaGpuiView* view, const KovaGpuiKeyEvent* event);
int kova_gpui_view_snapshot(KovaGpuiView* view, KovaGpuiJsonSink sink, void* context);
int kova_gpui_view_query(KovaGpuiView* view, const char* json, size_t len, KovaGpuiJsonSink sink, void* context);
int kova_gpui_view_act(KovaGpuiView* view, const char* json, size_t len, KovaGpuiJsonSink sink, void* context);
#ifdef __cplusplus
} // extern "C"
namespace kova::ui_host {
using Bounds = ui::Rect;
using CanvasOp = KovaGpuiCanvasOp;
using GpuView = KovaGpuiTexture;
class GpuiEmbedSurface {
public:
    GpuiEmbedSurface();
    ~GpuiEmbedSurface();
    GpuiEmbedSurface(const GpuiEmbedSurface&) = delete;
    GpuiEmbedSurface& operator=(const GpuiEmbedSurface&) = delete;
    void set_bounds(Bounds bounds);
    [[nodiscard]] Bounds bounds() const noexcept;
    void apply(ui::MountBatch batch);
    void set_canvas(ui::NodeId node, std::span<const CanvasOp> ops);
    void set_texture(ui::NodeId node, GpuView texture);
    void paint(const KovaGpuiPainter& painter);
    void set_input(KovaGpuiInput input);
    [[nodiscard]] ui::NodeId hit_test(float x, float y);
    [[nodiscard]] bool focus(ui::NodeId node);
    [[nodiscard]] ui::NodeId focused_node() const noexcept;
    [[nodiscard]] bool pointer(const KovaGpuiPointerEvent& event);
    [[nodiscard]] bool key(const KovaGpuiKeyEvent& event);
    void set_approval_banner(std::optional<std::string> prompt);
    [[nodiscard]] std::string agent_snapshot() const;
    [[nodiscard]] std::string agent_query(std::string_view request) const;
    [[nodiscard]] std::string agent_act(std::string_view request);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
using SurfaceElement = GpuiEmbedSurface;
[[nodiscard]] GpuiEmbedSurface& gpui_embed_surface(KovaGpuiView& view) noexcept;
} // namespace kova::ui_host
#endif
