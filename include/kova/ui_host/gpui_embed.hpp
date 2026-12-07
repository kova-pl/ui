#pragma once

#include "kova/ui/mount_batch.hpp"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ABI v1 for a GPUI Element. Set bounds after Element layout, apply the
 * engine's retained MountBatch, then call paint during Element::paint.
 * Coordinates are logical window pixels. Calls belong to the UI thread,
 * except agent tools with thread-safe controllers. Callback arguments are
 * borrowed for the call. Callbacks must return normally through the C ABI. */
enum {
    KOVA_GPUI_ABI_VERSION = 1,
    KOVA_GPUI_OK = 0,
    KOVA_GPUI_UNHANDLED = 1,
    KOVA_GPUI_INVALID = -1,
    KOVA_GPUI_ERROR = -2
};

typedef struct KovaGpuiView KovaGpuiView;

typedef struct KovaGpuiPaintContext {
    uint32_t node;
    KovaUiRect bounds;       /* Window-space bounding box */
    KovaUiRect clip;         /* Window-space scissor */
    KovaUiRect local_bounds; /* Origin (0, 0), before the transform */
    KovaMountComposite transform; /* Local-to-window matrix and effective opacity */
} KovaGpuiPaintContext;

enum {
    KOVA_GPUI_CANVAS_FILL_RECT = 0,
    KOVA_GPUI_CANVAS_STROKE_RECT = 1,
    KOVA_GPUI_CANVAS_LINE = 2,
    KOVA_GPUI_CANVAS_FILL_ELLIPSE = 3
};

typedef struct KovaGpuiCanvasOp {
    uint32_t kind;
    uint32_t rgba; /* 0xRRGGBBAA */
    KovaUiRect rect; /* For LINE, x/y is the start and w/h is the delta. */
    float stroke_width;
} KovaGpuiCanvasOp;

enum {
    KOVA_GPUI_TEXTURE_HOST = 0,
    KOVA_GPUI_TEXTURE_CV_PIXEL_BUFFER = 1,
    KOVA_GPUI_TEXTURE_DXGI = 2,
    KOVA_GPUI_TEXTURE_DMABUF = 3,
    KOVA_GPUI_TEXTURE_WGPU = 4
};

/* If retain and release are omitted, the embedder keeps the handle alive
 * until the slot is cleared/replaced or its node or surface is destroyed. */
typedef struct KovaGpuiTexture {
    uint64_t handle; /* Opaque native handle or embedder token. Zero clears the slot. */
    uint32_t kind;
    uint32_t width, height; /* Physical pixels */
    void* owner;
    void (*retain)(void* owner);
    void (*release)(void* owner);
} KovaGpuiTexture;

typedef struct KovaGpuiText {
    const char* utf8;
    size_t len;
    uint32_t font_token;
    float font_size;
    uint32_t rgba;
    const KovaMountTextSpanRun* spans;
    size_t span_count;
} KovaGpuiText;

/* Map box to GPUI paint quads, text to WindowTextSystem, and texture to the
 * platform surface backend. The adapter never reads back texture pixels.
 * The embedder retains imported texture resources through GPU completion. */
typedef struct KovaGpuiPainter {
    void* context;
    void (*box)(void*, const KovaGpuiPaintContext*, const KovaMountPaint*, float border_width);
    void (*canvas)(void*, const KovaGpuiPaintContext*, const KovaGpuiCanvasOp*, size_t);
    void (*texture)(void*, const KovaGpuiPaintContext*, const KovaGpuiTexture*);
    void (*text)(void*, const KovaGpuiPaintContext*, const KovaGpuiText*);
    void (*approval)(void*, KovaUiRect element_bounds, const char* prompt, size_t len);
} KovaGpuiPainter;

enum {
    KOVA_GPUI_POINTER_DOWN = 0,
    KOVA_GPUI_POINTER_UP = 1,
    KOVA_GPUI_POINTER_MOVE = 2,
    KOVA_GPUI_POINTER_WHEEL = 3,
    KOVA_GPUI_POINTER_CANCEL = 4
};

enum {
    KOVA_GPUI_MOD_SHIFT = 1,
    KOVA_GPUI_MOD_CONTROL = 2,
    KOVA_GPUI_MOD_ALT = 4,
    KOVA_GPUI_MOD_PLATFORM = 8
};

typedef struct KovaGpuiPointerEvent {
    uint32_t kind, pointer_id, button, modifiers;
    float x, y;     /* Window position */
    float dx, dy;   /* Scroll deltas for WHEEL */
    uint32_t click_count;
} KovaGpuiPointerEvent;

enum {
    KOVA_GPUI_KEY_DOWN = 0,
    KOVA_GPUI_KEY_UP = 1,
    KOVA_GPUI_KEY_TEXT = 2,
    KOVA_GPUI_IME_PREEDIT = 3,
    KOVA_GPUI_IME_COMMIT = 4
};

typedef struct KovaGpuiKeyEvent {
    uint32_t kind, modifiers;
    const char* key; /* GPUI keystroke name (e.g. "tab", "escape") */
    size_t key_len;
    const char* text; /* Committed text or current IME preedit */
    size_t text_len;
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
/* The embedder forwards events after GPUI routes them to this Element and its
 * FocusHandle. Clear focus with node zero when the Element loses GPUI focus. */
int kova_gpui_view_pointer(KovaGpuiView* view, const KovaGpuiPointerEvent* event);
int kova_gpui_view_key(KovaGpuiView* view, const KovaGpuiKeyEvent* event);

/* Agent tools use the bridge and trusted controller bindings installed by the
 * Kova application runtime. Policy and action failures are JSON receipts. */
int kova_gpui_view_snapshot(KovaGpuiView* view, KovaGpuiJsonSink sink, void* context);
int kova_gpui_view_query(KovaGpuiView* view, const char* json, size_t len, KovaGpuiJsonSink sink, void* context);
int kova_gpui_view_act(KovaGpuiView* view, const char* json, size_t len, KovaGpuiJsonSink sink, void* context);

#ifdef __cplusplus
} // extern "C"

#include "kova/ui/agent_bridge.hpp"

namespace kova::ui_host {

using Bounds = ui::Rect;
using CanvasOp = KovaGpuiCanvasOp;
using GpuView = KovaGpuiTexture;
using GpuiAgentBridge = ui::AgentBridge;

class GpuiEmbedSurface {
public:
    GpuiEmbedSurface();
    ~GpuiEmbedSurface();
    GpuiEmbedSurface(const GpuiEmbedSurface&) = delete;
    GpuiEmbedSurface& operator=(const GpuiEmbedSurface&) = delete;

    // The GPUI Element supplies its bounds after layout. Apply copies the
    // MountBatch, including its strings, and keeps the last valid scene on error.
    void set_bounds(Bounds bounds);
    [[nodiscard]] Bounds bounds() const noexcept;
    void apply(ui::MountBatch batch);
    void set_canvas(ui::NodeId node, std::span<const CanvasOp> ops);
    void set_texture(ui::NodeId node, GpuView texture);
    // The painter must not mutate the surface. Input callbacks may apply a
    // new frame synchronously and should return nonzero if they handled it.
    void paint(const KovaGpuiPainter& painter);
    void set_input(KovaGpuiInput input);
    [[nodiscard]] ui::NodeId hit_test(float x, float y);
    [[nodiscard]] bool focus(ui::NodeId node);
    [[nodiscard]] ui::NodeId focused_node() const noexcept;
    [[nodiscard]] bool pointer(const KovaGpuiPointerEvent& event);
    [[nodiscard]] bool key(const KovaGpuiKeyEvent& event);

    // The agent bridge owns policy and disclosure. An allow callback presents
    // the trusted human decision. paint() exposes that prompt as a ghost banner
    // outside the focus chain and agent mount registry.
    GpuiAgentBridge& install_agent_bridge(std::string_view hir, std::string_view sidecar,
                                         ui::AgentHost host = {});
    [[nodiscard]] GpuiAgentBridge* agent_bridge() noexcept;
    ui::AgentHandle mount_agent_node(ui::NodeId node, ui::AgentMount mount);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

using SurfaceElement = GpuiEmbedSurface;

// The C handle owns this surface. Use this to wire trusted C++ controllers to
// a handle hosted in GPUI. Its lifetime ends at kova_gpui_view_destroy().
[[nodiscard]] GpuiEmbedSurface& gpui_embed_surface(KovaGpuiView& view) noexcept;

} // namespace kova::ui_host
#endif
