#include "kova/ui/accessibility_json.hpp"
#include "kova/ui_host/gtk4_host.hpp"
#include "kova/ui_host/host_scene_core.hpp"

#include "kova/ui/paint_color.hpp"
#include "kova/ui/sim_window.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <list>
#include <limits>
#include <locale>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(KOVA_HAVE_GTK4)
#include <gtk/gtk.h>
#include <pango/pangocairo.h>
#endif

namespace kova::ui_host {
#if defined(KOVA_HAVE_GTK4)
namespace detail {
void cancel_native_file_choosers(GtkWidget* parent);
}
#endif

namespace {

namespace ui = kova::ui;

constexpr size_t kMaxCssClassBytes = 64;
constexpr float kFrameSeconds = 1.0f / 120.0f;
constexpr int64_t kFrameNanoseconds = 8'333'333;
constexpr float kSpringStiffness = 190.0f;
constexpr float kSpringDamping = 28.0f;

bool ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

bool ascii_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

bool ascii_ident_start(char c) {
    return ascii_alpha(c) || c == '_';
}

bool ascii_ident_continue(char c) {
    return ascii_ident_start(c) || ascii_digit(c) || c == '-';
}

bool valid_viewport(Viewport viewport) { return HostSceneCore::valid_viewport(viewport); }

bool valid_rect(Rect rect) {
    return std::isfinite(rect.x) && std::isfinite(rect.y) &&
           std::isfinite(rect.w) && std::isfinite(rect.h) &&
           rect.w >= 0 && rect.h >= 0;
}

bool valid_composite(const Composite& composite) { return HostSceneCore::valid_composite(composite); }
bool valid_paint(const Paint& paint) { return HostSceneCore::valid_paint(paint); }

void validate_gpu_frame(const Gtk4GpuFrame& frame) {
    if (!frame.width || !frame.height || frame.width > INT_MAX || frame.height > INT_MAX ||
        (!frame.dmabuf && !frame.memory)) {
        throw std::invalid_argument("invalid GTK4 GPU frame dimensions or backing");
    }
    if (const auto& dma = frame.dmabuf) {
        if (!dma->owner || !dma->fourcc || dma->planes.empty() || dma->planes.size() > 4 ||
            std::ranges::any_of(dma->planes, [](const auto& plane) {
                return plane.fd < 0 || plane.stride == 0;
            })) {
            throw std::invalid_argument("invalid GTK4 DMA-BUF planes or owner");
        }
    }
    if (const auto& memory = frame.memory) {
        if (!memory->owner || uint64_t(frame.width) * 4 > memory->stride ||
            memory->rgba.size() / frame.height < memory->stride) {
            throw std::invalid_argument("invalid GTK4 GPU pixel span, stride or owner");
        }
    }
}

std::array<float, 9> composite_fields(const Composite& composite) {
    return {
        composite.a, composite.b, composite.c, composite.d, composite.tx, composite.ty,
        composite.opacity, composite.scroll_x, composite.scroll_y,
    };
}

Composite composite_from_fields(const std::array<float, 9>& fields) {
    return {
        fields[0], fields[1], fields[2], fields[3], fields[4], fields[5],
        fields[6], fields[7], fields[8],
    };
}

size_t tier_index(DirtyTier tier) {
    const auto index = static_cast<size_t>(tier);
    if (index >= 4) throw std::invalid_argument("invalid UI dirty tier");
    return index;
}

void json_string(std::ostream& out, std::string_view value) { HostSceneCore::write_json_string(out, value); }

#if defined(KOVA_HAVE_GTK4)
template <class T>
auto own_object(T* object) {
    return std::unique_ptr<T, decltype(&g_object_unref)>(object, g_object_unref);
}

void release_gpu_owner(gpointer data) {
    delete static_cast<std::shared_ptr<const void>*>(data);
}

GdkTexture* memory_texture(const Gtk4GpuFrame& frame, const Gtk4MemoryFrame& memory) {
    auto* bytes = g_bytes_new_with_free_func(
        memory.rgba.data(), memory.rgba.size(), release_gpu_owner,
        new std::shared_ptr<const void>(memory.owner));
    auto* texture = gdk_memory_texture_new(
        frame.width, frame.height,
        memory.premultiplied ? GDK_MEMORY_R8G8B8A8_PREMULTIPLIED : GDK_MEMORY_R8G8B8A8,
        bytes, memory.stride);
    g_bytes_unref(bytes);
    return texture;
}

#if GTK_CHECK_VERSION(4, 14, 0)
GdkTexture* dmabuf_texture(GdkDisplay* display, const Gtk4GpuFrame& frame,
                           const Gtk4DmabufFrame& dma) {
    auto* formats = gdk_display_get_dmabuf_formats(display);
    if (!formats || !gdk_dmabuf_formats_contains(formats, dma.fourcc, dma.modifier)) return nullptr;

    const auto builder = own_object(gdk_dmabuf_texture_builder_new());
    gdk_dmabuf_texture_builder_set_display(builder.get(), display);
    gdk_dmabuf_texture_builder_set_width(builder.get(), frame.width);
    gdk_dmabuf_texture_builder_set_height(builder.get(), frame.height);
    gdk_dmabuf_texture_builder_set_fourcc(builder.get(), dma.fourcc);
    gdk_dmabuf_texture_builder_set_modifier(builder.get(), dma.modifier);
    gdk_dmabuf_texture_builder_set_premultiplied(builder.get(), dma.premultiplied);
    gdk_dmabuf_texture_builder_set_n_planes(builder.get(), dma.planes.size());
    for (size_t i = 0; i < dma.planes.size(); ++i) {
        const auto& plane = dma.planes[i];
        gdk_dmabuf_texture_builder_set_fd(builder.get(), i, plane.fd);
        gdk_dmabuf_texture_builder_set_stride(builder.get(), i, plane.stride);
        gdk_dmabuf_texture_builder_set_offset(builder.get(), i, plane.offset);
    }
    auto owner = std::make_unique<std::shared_ptr<const void>>(dma.owner);
    auto* texture = gdk_dmabuf_texture_builder_build(
        builder.get(), release_gpu_owner, owner.get(), nullptr);
    if (texture) owner.release();
    return texture;
}
#endif

PangoFontMap* text_font_map() {
    // Pango objects are confined to the thread using this font map. Only
    // serialized font identities and glyph geometry cross the handoff.
    thread_local auto map = own_object(pango_cairo_font_map_new());
    return map.get();
}

int pango_units(float pixels) {
    return static_cast<int>(std::clamp(std::round(double(pixels) * PANGO_SCALE), 1.0, double(INT_MAX)));
}

const char* text_font_family(uint32_t token) {
    return token == 4 ? "monospace" : "Sans";
}

bool text_font_semibold(uint32_t token) {
    return token == 2 || token == 3;
}

void configure_text_layout(PangoLayout* layout, std::string_view text, int wrap_width,
                           bool tabular_nums, std::span<const ui::TextSpanRun> spans = {}) {
    if (text.size() > INT_MAX) throw std::length_error("GTK4 text exceeds Pango length limit");
    pango_layout_set_text(layout, text.empty() ? "" : text.data(), static_cast<int>(text.size()));
    pango_layout_set_width(layout, wrap_width);
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    if (tabular_nums || !spans.empty()) {
        auto* attrs = pango_attr_list_new();
        if (tabular_nums) {
            pango_attr_list_insert(attrs, pango_attr_font_features_new("tnum=1"));
        }
        const auto to_pango16 = [](uint32_t byte_val) -> guint16 {
            const uint32_t v = byte_val & 0xffu;
            return static_cast<guint16>((v << 8) | v);
        };
        for (const auto& run : spans) {
            const guint start = static_cast<guint>(std::min<size_t>(run.byte_begin, text.size()));
            const guint end = static_cast<guint>(std::min<size_t>(run.byte_end, text.size()));
            if (end <= start) continue;
            const auto add_attr = [&](PangoAttribute* attr) {
                attr->start_index = start;
                attr->end_index = end;
                pango_attr_list_insert(attrs, attr);
            };
            if (run.color != 0) {
                add_attr(pango_attr_foreground_new(to_pango16(run.color >> 24),
                                                   to_pango16(run.color >> 16),
                                                   to_pango16(run.color >> 8)));
                if ((run.color & 0xffu) < 0xffu)
                    add_attr(pango_attr_foreground_alpha_new(to_pango16(run.color)));
            }
            if (run.bg != 0) {
                add_attr(pango_attr_background_new(to_pango16(run.bg >> 24),
                                                   to_pango16(run.bg >> 16),
                                                   to_pango16(run.bg >> 8)));
                if ((run.bg & 0xffu) < 0xffu)
                    add_attr(pango_attr_background_alpha_new(to_pango16(run.bg)));
            }
            if ((run.flags & 1u) != 0) {
                add_attr(pango_attr_underline_new(PANGO_UNDERLINE_SINGLE));
            }
        }
        pango_layout_set_attributes(layout, attrs);
        pango_attr_list_unref(attrs);
    }
}

TextMeasurement pango_text_measurement(PangoLayout* layout) {
    if (pango_layout_get_character_count(layout) == 0) return {};
    int measured_width, measured_height;
    pango_layout_get_size(layout, &measured_width, &measured_height);
    constexpr float scale = PANGO_SCALE;
    return {measured_width / scale, measured_height / scale,
            static_cast<uint32_t>(pango_layout_get_line_count(layout))};
}

Gtk4PreparedText pango_prepare(std::string_view text, uint32_t token, float size, float width,
                              bool tabular_nums) {
    if (text.empty()) return {};
    const auto context = own_object(pango_font_map_create_context(text_font_map()));
    const auto layout = own_object(pango_layout_new(context.get()));
    auto* font = pango_font_description_new();
    pango_font_description_set_family(font, text_font_family(token));
    pango_font_description_set_absolute_size(font, pango_units(size));
    if (text_font_semibold(token)) pango_font_description_set_weight(font, PANGO_WEIGHT_SEMIBOLD);
    pango_layout_set_font_description(layout.get(), font);
    pango_font_description_free(font);
    configure_text_layout(layout.get(), text, width > 0 ? pango_units(width) : -1, tabular_nums);

    Gtk4PreparedText prepared{.measurement = pango_text_measurement(layout.get())};
    constexpr float scale = PANGO_SCALE;
    std::map<PangoFont*, std::string> fonts;
    std::unique_ptr<PangoLayoutIter, decltype(&pango_layout_iter_free)> iter(
        pango_layout_get_iter(layout.get()), pango_layout_iter_free);
    do {
        const auto* run = pango_layout_iter_get_run_readonly(iter.get());
        if (!run || !run->item->analysis.font) continue;
        auto [entry, inserted] = fonts.try_emplace(run->item->analysis.font);
        if (inserted) {
            auto* identity = pango_font_serialize(entry->first);
            gsize bytes = 0;
            const auto* data = static_cast<const char*>(g_bytes_get_data(identity, &bytes));
            entry->second.assign(data, bytes);
            g_bytes_unref(identity);
        }
        PangoRectangle logical{};
        pango_layout_iter_get_run_extents(iter.get(), nullptr, &logical);
        auto& glyph_run = prepared.runs.emplace_back(
            Gtk4PreparedText::Run{entry->second, logical.x / scale,
                                 pango_layout_iter_get_run_baseline(iter.get()) / scale, {}});
        glyph_run.glyphs.reserve(run->glyphs->num_glyphs);
        for (int i = 0; i < run->glyphs->num_glyphs; ++i) {
            const auto& glyph = run->glyphs->glyphs[i];
            glyph_run.glyphs.push_back({glyph.glyph, glyph.geometry.width, glyph.geometry.x_offset,
                                      glyph.geometry.y_offset, bool(glyph.attr.is_cluster_start),
                                      bool(glyph.attr.is_color)});
        }
    } while (pango_layout_iter_next_run(iter.get()));
    return prepared;
}

GskRenderNode* text_render_node(const Gtk4PreparedText& text, const GdkRGBA& color) {
    const auto context = own_object(pango_font_map_create_context(text_font_map()));
    auto* snapshot = gtk_snapshot_new();
    using Font = decltype(own_object(static_cast<PangoFont*>(nullptr)));
    std::map<std::string_view, Font> fonts;
    for (const auto& run : text.runs) {
        auto font = fonts.find(run.font);
        if (font == fonts.end()) {
            auto* identity = g_bytes_new_static(run.font.data(), run.font.size());
            font = fonts.emplace(run.font, own_object(
                pango_font_deserialize(context.get(), identity, nullptr))).first;
            g_bytes_unref(identity);
        }
        if (!font->second) continue;
        auto* glyphs = pango_glyph_string_new();
        pango_glyph_string_set_size(glyphs, static_cast<int>(run.glyphs.size()));
        for (int i = 0; i < glyphs->num_glyphs; ++i) {
            const auto& glyph = run.glyphs[i];
            glyphs->glyphs[i] = {glyph.index, {glyph.advance, glyph.x_offset, glyph.y_offset},
                                 {glyph.cluster_start, glyph.color}};
            glyphs->log_clusters[i] = 0;
        }
        const graphene_point_t offset{run.x, run.baseline};
        if (auto* node = gsk_text_node_new(font->second.get(), glyphs, &color, &offset)) {
            gtk_snapshot_append_node(snapshot, node);
            gsk_render_node_unref(node);
        }
        pango_glyph_string_free(glyphs);
    }
    return gtk_snapshot_free_to_node(snapshot);
}

struct NativeTextLayout {
    std::string source;
    uint32_t font_token;
    float font_size;
    float width;
    bool tabular_nums;
    std::vector<ui::TextSpanRun> spans;
};

struct KovaGtkText {
    GtkWidget parent_instance;
    NativeTextLayout* layout;
    PangoLayout* shaped;
    guint context_serial;
    GskRenderNode* glyph_node;
    GdkRGBA color;
};

struct KovaGtkTextClass {
    GtkWidgetClass parent_class;
};

G_DEFINE_TYPE(KovaGtkText, kova_gtk_text, GTK_TYPE_WIDGET)

PangoLayout* kova_gtk_text_prepare(KovaGtkText& text) {
    auto* widget = GTK_WIDGET(&text);
    auto* context = gtk_widget_get_pango_context(widget);
    const auto serial = pango_context_get_serial(context);
    const auto& data = *text.layout;
    const bool mapped = gtk_widget_get_mapped(widget);
    const float width = mapped ? static_cast<float>(gtk_widget_get_width(widget)) : data.width;
    const int wrap_width = mapped || width > 0 ? pango_units(width) : -1;
    if (!text.shaped || pango_layout_get_context(text.shaped) != context ||
        text.context_serial != serial) {
        g_clear_object(&text.shaped);
        text.shaped = pango_layout_new(context);
        configure_text_layout(text.shaped, data.source, wrap_width, data.tabular_nums, data.spans);
        text.context_serial = serial;
        g_clear_pointer(&text.glyph_node, gsk_render_node_unref);
    } else if (pango_layout_get_width(text.shaped) != wrap_width) {
        pango_layout_set_width(text.shaped, wrap_width);
        g_clear_pointer(&text.glyph_node, gsk_render_node_unref);
    }
    return text.shaped;
}

void kova_gtk_text_snapshot(GtkWidget* widget, GtkSnapshot* snapshot) {
    auto& text = *reinterpret_cast<KovaGtkText*>(widget);
    if (!text.layout || text.layout->source.empty()) return;
    auto* layout = kova_gtk_text_prepare(text);
    GdkRGBA color;
#if GTK_CHECK_VERSION(4, 10, 0)
    gtk_widget_get_color(widget, &color);
#else
    gtk_style_context_get_color(gtk_widget_get_style_context(widget), &color);
#endif
    if (!text.glyph_node || !gdk_rgba_equal(&color, &text.color)) {
        g_clear_pointer(&text.glyph_node, gsk_render_node_unref);
        text.color = color;
        auto* glyphs = gtk_snapshot_new();
        gtk_snapshot_append_layout(glyphs, layout, &color);
        text.glyph_node = gtk_snapshot_free_to_node(glyphs);
    }
    if (text.glyph_node) gtk_snapshot_append_node(snapshot, text.glyph_node);
}

void kova_gtk_text_dispose(GObject* object) {
    auto& text = *reinterpret_cast<KovaGtkText*>(object);
    delete std::exchange(text.layout, nullptr);
    g_clear_object(&text.shaped);
    g_clear_pointer(&text.glyph_node, gsk_render_node_unref);
    G_OBJECT_CLASS(kova_gtk_text_parent_class)->dispose(object);
}

void kova_gtk_text_css_changed(GtkWidget* widget, GtkCssStyleChange* change) {
    GTK_WIDGET_CLASS(kova_gtk_text_parent_class)->css_changed(widget, change);
    gtk_widget_queue_draw(widget);
}

void kova_gtk_text_class_init(KovaGtkTextClass* klass) {
    G_OBJECT_CLASS(klass)->dispose = kova_gtk_text_dispose;
    auto* widget_class = GTK_WIDGET_CLASS(klass);
    widget_class->snapshot = kova_gtk_text_snapshot;
    widget_class->css_changed = kova_gtk_text_css_changed;
    gtk_widget_class_set_css_name(widget_class, "label");
    gtk_widget_class_set_accessible_role(widget_class, GTK_ACCESSIBLE_ROLE_LABEL);
}

void kova_gtk_text_init(KovaGtkText* text) {
    gtk_widget_set_overflow(GTK_WIDGET(text), GTK_OVERFLOW_HIDDEN);
}

struct KovaGtkMount {
    GtkWidget parent_instance;
    gboolean repaint_boundary;
    GskRenderNode* render_node;
    GdkTexture* gpu_texture;
};

struct KovaGtkMountClass {
    GtkWidgetClass parent_class;
};

G_DEFINE_TYPE(KovaGtkMount, kova_gtk_mount, GTK_TYPE_WIDGET)

void kova_gtk_mount_snapshot(GtkWidget* widget, GtkSnapshot* snapshot) {
    auto& mount = *reinterpret_cast<KovaGtkMount*>(widget);
    auto* contents = mount.repaint_boundary ? gtk_snapshot_new() : snapshot;
    for (GtkWidget* child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child)) {
        gtk_widget_snapshot_child(widget, child, contents);
    }
    if (mount.gpu_texture) {
        const graphene_rect_t bounds{
            {0, 0}, {float(gtk_widget_get_width(widget)), float(gtk_widget_get_height(widget))}};
        gtk_snapshot_append_texture(contents, mount.gpu_texture, &bounds);
    }
    if (!mount.repaint_boundary) return;

    // GTK invalidates the snapshot when children or the attached frame change.
    // The mount's own transform and opacity apply outside its retained subtree.
    g_clear_pointer(&mount.render_node, gsk_render_node_unref);
    mount.render_node = gtk_snapshot_free_to_node(contents);
    if (mount.render_node) gtk_snapshot_append_node(snapshot, mount.render_node);
}

void kova_gtk_mount_dispose(GObject* object) {
    auto& mount = *reinterpret_cast<KovaGtkMount*>(object);
    g_clear_pointer(&mount.render_node, gsk_render_node_unref);
    g_clear_object(&mount.gpu_texture);
    while (GtkWidget* child = gtk_widget_get_first_child(GTK_WIDGET(object))) {
        gtk_widget_unparent(child);
    }
    G_OBJECT_CLASS(kova_gtk_mount_parent_class)->dispose(object);
}

void kova_gtk_mount_class_init(KovaGtkMountClass* klass) {
    G_OBJECT_CLASS(klass)->dispose = kova_gtk_mount_dispose;
    auto* widget_class = GTK_WIDGET_CLASS(klass);
    widget_class->snapshot = kova_gtk_mount_snapshot;
    gtk_widget_class_set_layout_manager_type(widget_class, GTK_TYPE_BIN_LAYOUT);
    gtk_widget_class_set_css_name(widget_class, "kova-mount");
    gtk_widget_class_set_accessible_role(widget_class, GTK_ACCESSIBLE_ROLE_PRESENTATION);
}

void kova_gtk_mount_init(KovaGtkMount*) {}

struct KovaGtkVirtualLayer {
    GtkFixed parent_instance;
    void (*inspect)(void*) noexcept;
    void* host;
};
struct KovaGtkVirtualLayerClass {
    GtkFixedClass parent_class;
};

#if GTK_CHECK_VERSION(4, 10, 0)
void kova_gtk_virtual_layer_accessible_init(GtkAccessibleInterface* iface) {
    iface->get_first_accessible_child = +[](GtkAccessible* accessible) -> GtkAccessible* {
        auto* layer = reinterpret_cast<KovaGtkVirtualLayer*>(accessible);
        if (layer->inspect) layer->inspect(layer->host);
        auto* child = gtk_widget_get_first_child(GTK_WIDGET(layer));
        return child ? GTK_ACCESSIBLE(g_object_ref(child)) : nullptr;
    };
    // The inherited GtkWidget implementation supplies the context, parent and bounds.
}
G_DEFINE_TYPE_WITH_CODE(KovaGtkVirtualLayer, kova_gtk_virtual_layer, GTK_TYPE_FIXED,
    G_IMPLEMENT_INTERFACE(GTK_TYPE_ACCESSIBLE, kova_gtk_virtual_layer_accessible_init))
#else
G_DEFINE_TYPE(KovaGtkVirtualLayer, kova_gtk_virtual_layer, GTK_TYPE_FIXED)
#endif

void kova_gtk_virtual_layer_class_init(KovaGtkVirtualLayerClass* klass) {
    gtk_widget_class_set_accessible_role(GTK_WIDGET_CLASS(klass), GTK_ACCESSIBLE_ROLE_GROUP);
}

void kova_gtk_virtual_layer_init(KovaGtkVirtualLayer* layer) {
    gtk_widget_set_can_target(GTK_WIDGET(layer), false);
    gtk_widget_set_visible(GTK_WIDGET(layer), false);
}

struct KovaGtkVirtualElement {
    GtkWidget parent_instance;
};
struct KovaGtkVirtualElementClass {
    GtkWidgetClass parent_class;
};
G_DEFINE_TYPE(KovaGtkVirtualElement, kova_gtk_virtual_element, GTK_TYPE_WIDGET)

void kova_gtk_virtual_element_class_init(KovaGtkVirtualElementClass* klass) {
    GTK_WIDGET_CLASS(klass)->snapshot = +[](GtkWidget*, GtkSnapshot*) {};
}

void kova_gtk_virtual_element_init(KovaGtkVirtualElement* element) {
    auto* widget = GTK_WIDGET(element);
    gtk_widget_set_can_target(widget, false);
    gtk_widget_set_focusable(widget, false);
}

template <typename T>
void release_surface(gpointer data) {
    delete static_cast<std::shared_ptr<const T>*>(data);
}

GdkTexture* memory_texture(std::shared_ptr<const Gtk4MemorySurface> frame,
                           ui::GpuViewport viewport) {
    if (!frame || viewport.pixel_width > INT_MAX || viewport.pixel_height > INT_MAX ||
        frame->stride / 4 < viewport.pixel_width || viewport.pixel_width == 0 ||
        viewport.pixel_height == 0 || frame->bytes.size() / frame->stride < viewport.pixel_height) {
        return nullptr;
    }
    auto* hold = new std::shared_ptr<const Gtk4MemorySurface>(frame);
    GBytes* bytes = g_bytes_new_with_free_func(frame->bytes.data(), frame->bytes.size(),
                                             release_surface<Gtk4MemorySurface>, hold);
    GdkTexture* texture = gdk_memory_texture_new(
        viewport.pixel_width, viewport.pixel_height, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED,
        bytes, frame->stride);
    g_bytes_unref(bytes);
    return texture;
}

GdkTexture* frame_texture(GtkWidget* widget, const ui::GpuFrame& frame) {
    const auto dma = std::dynamic_pointer_cast<const Gtk4DmaBufSurface>(frame.surface);
    if (!dma) return memory_texture(std::dynamic_pointer_cast<const Gtk4MemorySurface>(frame.surface),
                                    frame.viewport);

#if defined(__linux__) && GTK_CHECK_VERSION(4, 14, 0)
    const bool valid = dma->storage && dma->fourcc != 0 && !dma->planes.empty() &&
        dma->planes.size() <= 4 && std::ranges::all_of(dma->planes, [](const auto& plane) {
            return plane.fd >= 0 && plane.stride != 0;
        });
    if (valid && frame.viewport.pixel_width <= INT_MAX && frame.viewport.pixel_height <= INT_MAX) {
        auto* hold = new std::shared_ptr<const Gtk4DmaBufSurface>(dma);
        auto* builder = gdk_dmabuf_texture_builder_new();
        gdk_dmabuf_texture_builder_set_display(builder, gtk_widget_get_display(widget));
        gdk_dmabuf_texture_builder_set_width(builder, frame.viewport.pixel_width);
        gdk_dmabuf_texture_builder_set_height(builder, frame.viewport.pixel_height);
        gdk_dmabuf_texture_builder_set_fourcc(builder, dma->fourcc);
        gdk_dmabuf_texture_builder_set_modifier(builder, dma->modifier);
        gdk_dmabuf_texture_builder_set_premultiplied(builder, dma->premultiplied);
        gdk_dmabuf_texture_builder_set_n_planes(builder, static_cast<guint>(dma->planes.size()));
        for (guint i = 0; i < dma->planes.size(); ++i) {
            const auto& plane = dma->planes[i];
            gdk_dmabuf_texture_builder_set_fd(builder, i, plane.fd);
            gdk_dmabuf_texture_builder_set_stride(builder, i, plane.stride);
            gdk_dmabuf_texture_builder_set_offset(builder, i, plane.offset);
        }
        GdkTexture* texture = gdk_dmabuf_texture_builder_build(
            builder, release_surface<Gtk4DmaBufSurface>, hold, nullptr);
        g_object_unref(builder);
        if (texture) return texture;
        delete hold;
    }
#else
    (void)widget;
#endif
    return memory_texture(dma->fallback, frame.viewport);
}

struct GtkGpuMount {
    std::shared_ptr<ui::GpuViewHost> host;
    GtkWidget* widget = nullptr;
    gulong render_signal = 0;
    std::shared_ptr<const Gtk4GlSurface> gl_frame;

    GtkGpuMount(std::shared_ptr<ui::GpuViewHost> renderer, GtkWidget* parent,
                Gtk4GpuPresentation presentation)
        : host(std::move(renderer)) {
        if (presentation == Gtk4GpuPresentation::GlArea) {
            widget = gtk_gl_area_new();
            gtk_gl_area_set_auto_render(GTK_GL_AREA(widget), FALSE);
            render_signal = g_signal_connect(widget, "render", G_CALLBACK(render_gl), this);
        } else {
            widget = gtk_picture_new();
            gtk_picture_set_can_shrink(GTK_PICTURE(widget), TRUE);
#if GTK_CHECK_VERSION(4, 8, 0)
            gtk_picture_set_content_fit(GTK_PICTURE(widget), GTK_CONTENT_FIT_FILL);
#else
            gtk_picture_set_keep_aspect_ratio(GTK_PICTURE(widget), FALSE);
#endif
        }
        g_object_ref_sink(widget);
        gtk_widget_set_can_target(widget, FALSE);
        if (GTK_IS_FIXED(parent)) {
            gtk_fixed_put(GTK_FIXED(parent), widget, 0, 0);
            gtk_widget_insert_after(widget, parent, nullptr);
        } else {
            gtk_widget_set_parent(widget, parent);
        }
    }

    ~GtkGpuMount() {
        if (render_signal) g_signal_handler_disconnect(widget, render_signal);
        if (GtkWidget* parent = gtk_widget_get_parent(widget)) {
            if (GTK_IS_FIXED(parent)) gtk_fixed_remove(GTK_FIXED(parent), widget);
            else gtk_widget_unparent(widget);
        }
        g_object_unref(widget);
        host->shutdown();
    }

    static gboolean render_gl(GtkGLArea* area, GdkGLContext*, gpointer data) {
        const auto& self = *static_cast<GtkGpuMount*>(data);
        return self.gl_frame && self.gl_frame->present(area);
    }

    bool present(Rect bounds) {
        float scale = gtk_widget_get_scale_factor(widget);
#if GTK_CHECK_VERSION(4, 12, 0)
        if (GtkNative* native = gtk_widget_get_native(widget)) {
            if (GdkSurface* surface = gtk_native_get_surface(native)) scale = gdk_surface_get_scale(surface);
        }
#endif
        host->resize(ui::GpuViewport::from_logical(bounds.w, bounds.h, scale));
        auto frame = host->take_frame();
        if (!frame) return false;
        if (render_signal) {
            const auto gl = std::dynamic_pointer_cast<const Gtk4GlSurface>(frame->surface);
            if (!gl) return false;
            gl_frame = gl;
            gtk_gl_area_queue_render(GTK_GL_AREA(widget));
        } else {
            GdkTexture* texture = frame_texture(widget, *frame);
            if (!texture) return false;
            gtk_picture_set_paintable(GTK_PICTURE(widget), GDK_PAINTABLE(texture));
            g_object_unref(texture);
        }
        return true;
    }
};

void write_css_rgba(std::ostream& css, uint32_t bits) {
    const auto rgba = ui::rgba8_from_rrggbbaa(bits);
    css << "rgba(" << static_cast<unsigned>(rgba.r) << ','
        << static_cast<unsigned>(rgba.g) << ',' << static_cast<unsigned>(rgba.b) << ','
        << static_cast<double>(rgba.a) / 255.0 << ')';
}
#endif

} // namespace

AccessibleRole accessible_role_for(Role role) noexcept {
    return ui::valid_role(role) ? role : Role::None;
}

std::string_view accessible_role_name(AccessibleRole role) noexcept {
    return ui::role_name(role);
}

std::string_view atspi_role_name(AccessibleRole role) noexcept {
    switch (role) {
    case AccessibleRole::None: return "unknown";
    case AccessibleRole::Group: return "grouping";
    case AccessibleRole::Heading: return "heading";
    case AccessibleRole::Text: return "label";
    case AccessibleRole::Button: return "push button";
    case AccessibleRole::Link: return "link";
    case AccessibleRole::Image: return "image";
    case AccessibleRole::List: return "list";
    case AccessibleRole::ListItem: return "list item";
    case AccessibleRole::Option: return "option";
    case AccessibleRole::TextBox: return "text";
    case AccessibleRole::Dialog: return "dialog";
    case AccessibleRole::Status: return "status bar";
    case AccessibleRole::Menu: return "menu";
    case AccessibleRole::MenuItem: return "menu item";
    case AccessibleRole::TabList: return "page tab list";
    case AccessibleRole::Tab: return "page tab";
    case AccessibleRole::TabPanel: return "panel";
    case AccessibleRole::Tree: return "tree";
    case AccessibleRole::TreeItem: return "tree item";
    case AccessibleRole::Table: return "table";
    case AccessibleRole::Row: return "table row";
    case AccessibleRole::Cell: return "table cell";
    case AccessibleRole::ColumnHeader: return "column header";
    case AccessibleRole::Separator: return "separator";
    case AccessibleRole::Paragraph: return "paragraph";
    }
    return "unknown";
}

std::string_view primitive_name(PrimitiveKind primitive) noexcept {
    switch (primitive) {
    case PrimitiveKind::View: return "View";
    case PrimitiveKind::Text: return "Text";
    case PrimitiveKind::Image: return "Image";
    case PrimitiveKind::Scroll: return "Scroll";
    case PrimitiveKind::VirtualList: return "VirtualList";
    case PrimitiveKind::Input: return "Input";
    case PrimitiveKind::Canvas: return "Canvas";
    case PrimitiveKind::Overlay: return "Overlay";
    }
    return "View";
}

std::optional<std::string> sanitize_gtk_css_class(std::string_view text) {
    while (!text.empty() && ascii_space(text.front())) text.remove_prefix(1);
    while (!text.empty() && ascii_space(text.back())) text.remove_suffix(1);
    if (text.empty() || text.size() > kMaxCssClassBytes || !ascii_ident_start(text.front())) {
        return std::nullopt;
    }
    if (!std::all_of(text.begin() + 1, text.end(), ascii_ident_continue)) return std::nullopt;
    return std::string(text);
}

#if defined(KOVA_HAVE_GTK4)
namespace {

// gtk_im_context_get_preedit_string reports character counts in UTF-8.
// Convert the cursor and text independently so astral characters count twice.
std::optional<std::u16string> input_utf16(const char* utf8, glong bytes = -1) {
    glong length = 0;
    std::unique_ptr<gunichar2, decltype(&g_free)> utf16(
        g_utf8_to_utf16(utf8, bytes, nullptr, &length, nullptr), g_free);
    if (!utf16 || static_cast<unsigned long>(length) > std::numeric_limits<uint32_t>::max()) return {};
    return std::u16string(utf16.get(), utf16.get() + length);
}

ui::ModMask input_modifiers(GdkModifierType flags) {
    using kova::view_backend::Modifier;
    return ((flags & GDK_SHIFT_MASK) ? Modifier::Shift : 0) |
           ((flags & GDK_CONTROL_MASK) ? Modifier::Control : 0) |
           ((flags & GDK_ALT_MASK) ? Modifier::Alt : 0) |
           ((flags & (GDK_SUPER_MASK | GDK_META_MASK)) ? Modifier::Meta : 0) |
           ((flags & GDK_LOCK_MASK) ? Modifier::CapsLock : 0);
}

ui::PhysicalKey physical_key(guint keycode) {
    // GDK X11 and Wayland keyboard events use XKB codes (evdev + 8).
    constexpr uint8_t usages[] = {
        0,41,30,31,32,33,34,35,36,37,38,39,45,46,42,43,
        20,26,8,21,23,28,24,12,18,19,47,48,40,224,4,22,
        7,9,10,11,13,14,15,51,52,53,225,49,29,27,6,25,
        5,17,16,54,55,56,229,85,226,44,57,58,59,60,61,62,
        63,64,65,66,67,83,71,95,96,97,86,92,93,94,87,89,
        90,91,98,99,0,0,100,68,69,0,0,0,0,0,0,0,
        88,228,84,70,230,0,74,82,75,80,79,77,81,78,73,76,
        0,0,0,0,102,103,0,72,0,0,0,0,0,227,231,101,
    };
    return keycode >= 8 && keycode - 8 < std::size(usages)
        ? static_cast<ui::PhysicalKey>(usages[keycode - 8]) : ui::PhysicalKey::Unknown;
}

ui::Key logical_key(guint keyval) {
    using enum ui::Key;
    switch (keyval) {
    case GDK_KEY_Return: case GDK_KEY_KP_Enter: return Enter;
    case GDK_KEY_Tab: case GDK_KEY_ISO_Left_Tab: return Tab;
    case GDK_KEY_Escape: return Escape;
    case GDK_KEY_BackSpace: return Backspace;
    case GDK_KEY_Delete: case GDK_KEY_KP_Delete: return Delete;
    case GDK_KEY_Insert: case GDK_KEY_KP_Insert: return Insert;
    case GDK_KEY_Home: case GDK_KEY_KP_Home: return Home;
    case GDK_KEY_End: case GDK_KEY_KP_End: return End;
    case GDK_KEY_Page_Up: case GDK_KEY_KP_Page_Up: return PageUp;
    case GDK_KEY_Page_Down: case GDK_KEY_KP_Page_Down: return PageDown;
    case GDK_KEY_Left: case GDK_KEY_KP_Left: return ArrowLeft;
    case GDK_KEY_Right: case GDK_KEY_KP_Right: return ArrowRight;
    case GDK_KEY_Up: case GDK_KEY_KP_Up: return ArrowUp;
    case GDK_KEY_Down: case GDK_KEY_KP_Down: return ArrowDown;
    case GDK_KEY_Shift_L: case GDK_KEY_Shift_R: return Shift;
    case GDK_KEY_Control_L: case GDK_KEY_Control_R: return Control;
    case GDK_KEY_Alt_L: case GDK_KEY_Alt_R: return Alt;
    case GDK_KEY_Super_L: case GDK_KEY_Super_R: return Meta;
    case GDK_KEY_Caps_Lock: return CapsLock;
    default:
        if (keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F12)
            return static_cast<ui::Key>(static_cast<uint32_t>(F1) + keyval - GDK_KEY_F1);
        return static_cast<ui::Key>(gdk_keyval_to_unicode(keyval));
    }
}

constexpr auto kRichInputKey = "kova-rich-input";
constexpr auto kRichInputNodeId = "kova-input-node-id";

const char* cursor_name(ui::CursorStyle style) {
    using enum ui::CursorStyle;
    switch (style) {
    case Auto: return nullptr;
    case Default: return "default";
    case IBeam: return "text";
    case Pointer: return "pointer";
    case Crosshair: return "crosshair";
    case ResizeEW: return "ew-resize";
    case ResizeNS: return "ns-resize";
    case Grab: return "grab";
    case Grabbing: return "grabbing";
    case NotAllowed: return "not-allowed";
    }
    return nullptr;
}

struct GtkRichInput {
    GtkWidget* root;
    std::weak_ptr<ui::SimWindow> scene;
    std::unordered_set<guint> down;
    graphene_point_t point{};
    graphene_point_t last_click{};
    guint32 click_time = 0;
    guint click_button = 0;
    uint8_t clicks = 0;
    bool scrolling = false;
    bool pointer_inside = false;
    GtkWidget* cursor_widget = nullptr;
    GdkCursor* old_cursor = nullptr;
    bool root_cursor = false;
    ui::CursorStyle active_cursor = ui::CursorStyle::Auto;

    ~GtkRichInput() { reset_cursor(); }

    void reset_cursor() {
        const auto widget = own_object(std::exchange(cursor_widget, nullptr));
        const auto cursor = own_object(std::exchange(old_cursor, nullptr));
        const auto restore_root = std::exchange(root_cursor, false);
        active_cursor = ui::CursorStyle::Auto;
        // Setting a cursor emits notify::cursor synchronously.
        if (widget) gtk_widget_set_cursor(widget.get(), cursor.get());
        else if (restore_root) gtk_widget_set_cursor(root, cursor.get());
    }

    void refresh_cursor() {
        const auto target = scene.lock();
        const auto style = target && (pointer_inside || target->has_pointer_capture())
            ? target->cursor_at(point.x, point.y) : ui::CursorStyle::Auto;
        const auto* name = cursor_name(style);
        GtkWidget* widget = name ? gtk_widget_pick(root, point.x, point.y, GTK_PICK_DEFAULT) : nullptr;
        if (!widget && name) widget = root;
        if (style == active_cursor && widget == (root_cursor ? root : cursor_widget)) return;
        const auto picked = own_object(widget ? GTK_WIDGET(g_object_ref(widget)) : nullptr);
        reset_cursor();
        if (!widget || scene.lock() != target) return;
        auto* cursor = gdk_cursor_new_from_name(name, nullptr);
        if (!cursor) return;
        // GTK's text widgets can provide their own cursor. Preserve it while
        // a Keel cursor is installed on the widget under the pointer.
        root_cursor = widget == root;
        if (!root_cursor) cursor_widget = GTK_WIDGET(g_object_ref(widget));
        old_cursor = gtk_widget_get_cursor(widget);
        if (old_cursor) g_object_ref(old_cursor);
        active_cursor = style;
        gtk_widget_set_cursor(widget, cursor);
        g_object_unref(cursor);
    }

    bool event(GdkEvent* event) {
        const auto target = scene.lock();
        if (!target) return false;
        const auto type = gdk_event_get_event_type(event);
        const auto mods = input_modifiers(gdk_event_get_modifier_state(event));
        const auto time = gdk_event_get_time(event);
        if (type == GDK_KEY_PRESS || type == GDK_KEY_RELEASE) {
            const auto code = gdk_key_event_get_keycode(event);
            if (type == GDK_KEY_RELEASE) {
                down.erase(code);
                return false;
            }
            const auto keyval = gdk_key_event_get_keyval(event);
            const bool repeat = !down.insert(code).second;
            NodeId focused = ui::kNoNode;
            if (auto* window = gtk_widget_get_root(root); window && GTK_IS_WINDOW(window)) {
                for (auto* widget = gtk_window_get_focus(GTK_WINDOW(window)); widget && widget != root;
                     widget = gtk_widget_get_parent(widget)) {
                    focused = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(widget), kRichInputNodeId));
                    if (focused != ui::kNoNode) break;
                }
            }
            return target->key_event({logical_key(keyval), physical_key(code), mods, repeat, time}, false, focused) ||
                ((keyval == GDK_KEY_Menu || (keyval == GDK_KEY_F10 &&
                  (mods & kova::view_backend::Modifier::Shift))) && target->context_menu(focused));
        }

        if (type == GDK_GRAB_BROKEN || (type == GDK_FOCUS_CHANGE && !gdk_focus_event_get_in(event))) {
            down.clear();
            scrolling = false;
            if (target->has_pointer_capture())
                target->pointer_event({ui::PointerKind::Cancel, point.x, point.y, {}, 0, mods, time});
            return false;
        }

        double x = 0, y = 0;
        if (gdk_event_get_position(event, &x, &y)) {
            auto* native = gtk_widget_get_native(root);
            if (!native || gdk_event_get_surface(event) != gtk_native_get_surface(native)) return false;
            double offset_x = 0, offset_y = 0;
            gtk_native_get_surface_transform(native, &offset_x, &offset_y);
            const graphene_point_t position{static_cast<float>(x + offset_x), static_cast<float>(y + offset_y)};
            if (!gtk_widget_compute_point(GTK_WIDGET(native), root, &position, &point)) return false;
        }
        if (type == GDK_SCROLL) {
            double dx = 0, dy = 0;
            const auto direction = gdk_scroll_event_get_direction(event);
            const bool precise = direction == GDK_SCROLL_SMOOTH;
            auto phase = ui::WheelPhase::None;
            if (precise) {
                gdk_scroll_event_get_deltas(event, &dx, &dy);
                const bool stop = gdk_scroll_event_is_stop(event);
                phase = stop ? ui::WheelPhase::End : scrolling ? ui::WheelPhase::Update : ui::WheelPhase::Begin;
                scrolling = !stop;
            } else {
                dx = direction == GDK_SCROLL_RIGHT ? 1 : direction == GDK_SCROLL_LEFT ? -1 : 0;
                dy = direction == GDK_SCROLL_DOWN ? 1 : direction == GDK_SCROLL_UP ? -1 : 0;
            }
            return target->wheel_event(point.x, point.y,
                {static_cast<float>(dx), static_cast<float>(dy), precise, phase, mods});
        }

        using enum ui::PointerKind;
        using Button = ui::PointerButton;
        ui::PointerEvent pointer{Move, point.x, point.y, Button::None, 0, mods, time};
        switch (type) {
        case GDK_BUTTON_PRESS:
        case GDK_BUTTON_RELEASE: {
            const auto button = gdk_button_event_get_button(event);
            pointer.kind = type == GDK_BUTTON_PRESS ? Down : Up;
            switch (button) {
            case 1: pointer.button = Button::Primary; break;
            case 2: pointer.button = Button::Middle; break;
            case 3: pointer.button = Button::Secondary; break;
            case 8: pointer.button = Button::Back; break;
            case 9: pointer.button = Button::Forward; break;
            }
            if (pointer.kind == Down) {
                gint interval = 0, distance = 0;
                g_object_get(gtk_widget_get_settings(root), "gtk-double-click-time", &interval,
                             "gtk-double-click-distance", &distance, nullptr);
                const bool consecutive = button == click_button && time - click_time <= guint(interval) &&
                    std::abs(point.x - last_click.x) <= distance && std::abs(point.y - last_click.y) <= distance;
                clicks = consecutive ? static_cast<uint8_t>(std::min(255, clicks + 1)) : 1;
                click_time = time;
                click_button = button;
                last_click = point;
            }
            if (button == click_button) pointer.clicks = clicks;
            break;
        }
        case GDK_MOTION_NOTIFY: break;
        case GDK_ENTER_NOTIFY: pointer.kind = Enter; break;
        case GDK_LEAVE_NOTIFY: pointer.kind = Leave; break;
        default: return false;
        }
        pointer_inside = pointer.kind != Leave && point.x >= 0 && point.y >= 0 &&
            point.x < gtk_widget_get_width(root) && point.y < gtk_widget_get_height(root);
        const bool handled = target->pointer_event(pointer);
        refresh_cursor();
        return (pointer.kind == Down && gdk_event_triggers_context_menu(event) &&
                target->context_menu(point.x, point.y)) || handled;
    }
};

using GtkMimeList = std::vector<std::pair<std::string, std::string>>;

GtkMimeList transfer_mimes(GdkContentFormats* formats) {
    gsize count = 0;
    const auto types = gdk_content_formats_get_mime_types(formats, &count);
    GtkMimeList result;
    if (gdk_content_formats_contain_mime_type(formats, ui::kTransferEnvelope.data()))
        result.emplace_back(ui::kTransferEnvelope, ui::kTransferEnvelope);
    for (gsize i = 0; i < count && result.size() < 65; ++i) {
        const std::string_view native = types[i];
        const auto mime = native == "text/plain;charset=utf-8" || native == "UTF8_STRING"
            ? std::string_view("text/plain") : native;
        if (!ui::transfer_mime_supported(mime)) continue;
        const auto found = std::ranges::find(result, mime, &GtkMimeList::value_type::first);
        if (found == result.end()) result.emplace_back(mime, native);
        else if (native == mime) found->second = native;
    }
    return result;
}

GdkContentProvider* transfer_provider(const ui::TransferData& data) {
    const auto envelope = ui::encode_transfer(data);
    if (!envelope || data.empty()) return nullptr;
    std::map<std::string, const ui::TransferBytes*, std::less<>> formats;
    formats.emplace(ui::kTransferEnvelope, &*envelope);
    for (const auto& item : data)
        for (const auto& [mime, bytes] : item.formats) formats.try_emplace(mime, &bytes);
    if (const auto plain = formats.find("text/plain"); plain != formats.end())
        formats.emplace("text/plain;charset=utf-8", plain->second);
    std::vector<GdkContentProvider*> providers;
    providers.reserve(formats.size());
    for (const auto& [mime, bytes] : formats) {
        auto* value = g_bytes_new(bytes->data(), bytes->size());
        providers.push_back(gdk_content_provider_new_for_bytes(mime.c_str(), value));
        g_bytes_unref(value);
    }
    return gdk_content_provider_new_union(providers.data(), providers.size());
}

// Read each advertised type without blocking the display's dispatch thread.
struct GtkTransferRead {
    GObject* source;
    GtkMimeList formats;
    ui::TransferRead complete;
    GInputStream* stream = nullptr;
    GCancellable* cancel = nullptr;
    gulong changed = 0;
    size_t index = 0;
    bool open_failed = false;
    size_t remaining = ui::kMaxTransferBytes;
    std::array<const char*, 2> native{};
    ui::TransferItem item;
    ui::TransferBytes bytes;

    GtkTransferRead(GObject* value, GtkMimeList types, ui::TransferRead callback)
        : source(G_OBJECT(g_object_ref(value))), formats(std::move(types)), complete(std::move(callback)) {}

    ~GtkTransferRead() {
        if (changed) g_signal_handler_disconnect(source, changed);
        g_clear_object(&cancel);
        g_clear_object(&stream);
        g_object_unref(source);
    }

    static void finish(std::unique_ptr<GtkTransferRead> self, std::optional<ui::TransferData> data) noexcept {
        try { self->complete(std::move(data)); }
        catch (...) {}
    }

    static void next(std::unique_ptr<GtkTransferRead> self) noexcept {
        if (self->cancel && g_cancellable_is_cancelled(self->cancel))
            return finish(std::move(self), std::nullopt);
        if (self->index == self->formats.size()) {
            if (self->open_failed && self->item.formats.empty())
                return finish(std::move(self), std::nullopt);
            ui::TransferData result;
            try {
                if (!self->item.formats.empty()) result.push_back(std::move(self->item));
            } catch (...) { return finish(std::move(self), std::nullopt); }
            return finish(std::move(self), std::move(result));
        }
        self->native[0] = self->formats[self->index].second.c_str();
        auto* read = self.release();
        if (GDK_IS_CLIPBOARD(read->source))
            gdk_clipboard_read_async(GDK_CLIPBOARD(read->source), read->native.data(),
                                     G_PRIORITY_DEFAULT, read->cancel, opened, read);
        else
            gdk_drop_read_async(GDK_DROP(read->source), read->native.data(),
                                G_PRIORITY_DEFAULT, read->cancel, opened, read);
    }

    static void opened(GObject* source, GAsyncResult* result, gpointer data) noexcept {
        auto self = std::unique_ptr<GtkTransferRead>(static_cast<GtkTransferRead*>(data));
        const char* mime = nullptr;
        self->stream = GDK_IS_CLIPBOARD(source)
            ? gdk_clipboard_read_finish(GDK_CLIPBOARD(source), result, &mime, nullptr)
            : gdk_drop_read_finish(GDK_DROP(source), result, &mime, nullptr);
        if (self->stream) return read_chunk(std::move(self));
        self->open_failed = true;
        ++self->index;
        next(std::move(self));
    }

    static void read_chunk(std::unique_ptr<GtkTransferRead> self) noexcept {
        auto* read = self.release();
        g_input_stream_read_bytes_async(read->stream, 64 * 1024, G_PRIORITY_DEFAULT, read->cancel,
                                        chunk, read);
    }

    static void chunk(GObject* source, GAsyncResult* result, gpointer data) noexcept {
        auto self = std::unique_ptr<GtkTransferRead>(static_cast<GtkTransferRead*>(data));
        auto value = std::unique_ptr<GBytes, decltype(&g_bytes_unref)>(
            g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, nullptr), g_bytes_unref);
        try {
            if (!value || (self->cancel && g_cancellable_is_cancelled(self->cancel)))
                return finish(std::move(self), std::nullopt);
            gsize size = 0;
            const auto* bytes = static_cast<const uint8_t*>(g_bytes_get_data(value.get(), &size));
            if (size) {
                if (self->bytes.size() > self->remaining || size > self->remaining - self->bytes.size())
                    return finish(std::move(self), std::nullopt);
                self->bytes.insert(self->bytes.end(), bytes, bytes + size);
                return read_chunk(std::move(self));
            }
            const auto& [mime, native] = self->formats[self->index++];
            if (mime == ui::kTransferEnvelope) {
                if (auto decoded = ui::decode_transfer(self->bytes))
                    return finish(std::move(self), std::move(decoded));
            } else {
                const size_t used = 12 + mime.size() + self->bytes.size();
                if (used > self->remaining) return finish(std::move(self), std::nullopt);
                self->remaining -= used;
                self->item.formats.emplace(mime, std::move(self->bytes));
            }
            self->bytes.clear();
            g_clear_object(&self->stream);
            next(std::move(self));
        } catch (...) {
            if (self) finish(std::move(self), std::nullopt);
        }
    }
};

void start_transfer_read(GObject* source, GtkMimeList formats, ui::TransferRead complete) {
    auto read = std::make_unique<GtkTransferRead>(source, std::move(formats), std::move(complete));
    if (GDK_IS_CLIPBOARD(source)) {
        read->cancel = g_cancellable_new();
        read->changed = g_signal_connect_swapped(source, "changed", G_CALLBACK(g_cancellable_cancel), read->cancel);
    }
    GtkTransferRead::next(std::move(read));
}

struct GtkDropBinding {
    std::weak_ptr<ui::SimWindow> scene;
    float x = 0, y = 0;
};

using GtkDropBindingRef = std::shared_ptr<GtkDropBinding>;
constexpr auto kDropTargetKey = "kova-drop-target";
constexpr auto kDragSourceKey = "kova-drag-source";

GdkDragAction hover_drop(GtkDropTargetAsync*, GdkDrop* drop, double x, double y, gpointer opaque) {
    const auto binding = *static_cast<GtkDropBindingRef*>(opaque);
    binding->x = static_cast<float>(x);
    binding->y = static_cast<float>(y);
    const auto scene = binding->scene.lock();
    if (!scene) return static_cast<GdkDragAction>(0);
    try {
        ui::TransferItem item;
        for (const auto& [mime, format] : transfer_mimes(gdk_drop_get_formats(drop)))
            if (mime != ui::kTransferEnvelope) item.formats.try_emplace(mime);
        ui::TransferData offer;
        if (!item.formats.empty()) offer.push_back(std::move(item));
        if ((gdk_drop_get_actions(drop) & GDK_ACTION_COPY) &&
            scene->drop_event({binding->x, binding->y, ui::DropPhase::Hover, std::move(offer)}))
            return GDK_ACTION_COPY;
    } catch (...) {}
    return static_cast<GdkDragAction>(0);
}

class GtkSurfaceInput : public std::enable_shared_from_this<GtkSurfaceInput> {
public:
    GtkSurfaceInput(GtkWidget* widget, GtkWidget* root, std::shared_ptr<const ui::TextInputClient> client)
        : widget_(widget), root_(root), client_(std::move(client)), context_(gtk_im_multicontext_new()),
          was_focusable_(gtk_widget_get_focusable(widget)) {
        gtk_im_context_set_client_widget(context_, widget_);
        gtk_im_context_set_use_preedit(context_, TRUE);
        g_signal_connect(context_, "preedit-changed", G_CALLBACK(+[](GtkIMContext*, gpointer data) {
            auto self = static_cast<GtkSurfaceInput*>(data)->shared_from_this();
            self->preedit_changed();
        }), this);
        g_signal_connect(context_, "commit", G_CALLBACK(+[](GtkIMContext*, const char* value, gpointer data) {
            auto self = static_cast<GtkSurfaceInput*>(data)->shared_from_this();
            if (!self->focused_ || self->resetting_) return;
            if (const auto text = input_utf16(value)) {
                self->clear_cancel();
                self->client_->replace_text(std::nullopt, *text);
                self->update_geometry();
            }
        }), this);
        g_signal_connect(widget_, "notify::has-focus", G_CALLBACK(+[](GtkWidget*, GParamSpec*, gpointer data) {
            auto self = static_cast<GtkSurfaceInput*>(data)->shared_from_this();
            self->update_focus();
        }), this);
        keys_ = gtk_event_controller_legacy_new();
        gtk_event_controller_set_propagation_phase(keys_, GTK_PHASE_CAPTURE);
        g_signal_connect(keys_, "event", G_CALLBACK(+[](GtkEventController*, GdkEvent* event, gpointer data) -> gboolean {
            auto self = static_cast<GtkSurfaceInput*>(data)->shared_from_this();
            return self->key(event);
        }), this);
        gtk_widget_add_controller(widget_, keys_);
    }

    ~GtkSurfaceInput() { g_object_unref(context_); }

    void attach() {
        gtk_widget_set_focusable(widget_, TRUE);
        update_focus();
    }

    void disconnect(bool cancel) {
        clear_cancel();
        if (!widget_) return;
        g_signal_handlers_disconnect_by_data(widget_, this);
        g_signal_handlers_disconnect_by_data(context_, this);
        g_signal_handlers_disconnect_by_data(keys_, this);
        GtkWidget* widget = std::exchange(widget_, nullptr);
        gtk_widget_remove_controller(widget, keys_);
        if (std::exchange(focused_, false)) gtk_im_context_focus_out(context_);
        gtk_im_context_set_client_widget(context_, nullptr);
        gtk_widget_set_focusable(widget, was_focusable_);
        if (cancel) client_->cancel_composition();
    }

    [[nodiscard]] GtkIMContext* context() const noexcept { return context_; }
    [[nodiscard]] bool focused() const noexcept { return focused_; }
    [[nodiscard]] bool composing() const { return focused_ && client_->composing(); }

    void update_geometry() const {
        if (!focused_) return;
        const auto bounds = client_->caret_bounds();
        if (!widget_ || !bounds || !valid_rect(*bounds)) return;
        graphene_matrix_t transform;
        if (!gtk_widget_compute_transform(root_, widget_, &transform)) return;
        const auto rect = GRAPHENE_RECT_INIT(bounds->x, bounds->y, bounds->w, bounds->h);
        graphene_rect_t local;
        graphene_matrix_transform_bounds(&transform, &rect, &local);
        if (!valid_rect({local.origin.x, local.origin.y, local.size.width, local.size.height})) return;
        // Saturate before converting to the platform integer coordinates.
        const auto pixel = [](double value) {
            return static_cast<int>(std::clamp(value, double(INT_MIN), double(INT_MAX)));
        };
        const GdkRectangle caret{
            pixel(std::floor(local.origin.x)), pixel(std::floor(local.origin.y)),
            pixel(std::ceil(local.size.width)), pixel(std::ceil(local.size.height)),
        };
        gtk_im_context_set_cursor_location(context_, &caret);
    }

private:
    void update_focus() {
        if (!widget_) return;
        const bool focused = gtk_widget_has_focus(widget_);
        if (focused == focused_) return;
        focused_ = focused;
        if (focused) {
            gtk_im_context_focus_in(context_);
            update_geometry();
        } else {
            gtk_im_context_focus_out(context_);
            cancel_composition();
        }
    }

    void clear_cancel() {
        if (cancel_idle_) g_source_remove(std::exchange(cancel_idle_, 0));
    }

    void cancel_composition() {
        clear_cancel();
        resetting_ = true;
        gtk_im_context_reset(context_);
        client_->cancel_composition();
        resetting_ = false;
        update_geometry();
    }

    void preedit_changed() {
        if (!focused_ || resetting_) return;
        char* utf8 = nullptr;
        int cursor = 0;
        gtk_im_context_get_preedit_string(context_, &utf8, nullptr, &cursor);
        const std::unique_ptr<char, decltype(&g_free)> value(utf8, g_free);
        if (!widget_ || !focused_ || resetting_) return;
        if (!utf8 || *utf8 == '\0') {
            // IMs may clear preedit and emit commit in either order. Keep the
            // replacement target live until the current dispatch completes.
            if (cancel_idle_ || !client_->composing()) return;
            if (!widget_ || !focused_ || resetting_ || cancel_idle_) return;
            using WeakInput = std::weak_ptr<GtkSurfaceInput>;
            cancel_idle_ = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, +[](gpointer data) -> gboolean {
                if (auto self = static_cast<WeakInput*>(data)->lock()) {
                    self->cancel_idle_ = 0;
                    self->client_->cancel_composition();
                    self->update_geometry();
                }
                return G_SOURCE_REMOVE;
            }, new WeakInput(weak_from_this()), +[](gpointer data) {
                delete static_cast<WeakInput*>(data);
            });
            return;
        }
        const auto text = input_utf16(utf8);
        if (!text) return;
        const auto chars = g_utf8_strlen(utf8, -1);
        const auto prefix = g_utf8_offset_to_pointer(utf8, std::clamp<glong>(cursor, 0, chars));
        const auto before_caret = input_utf16(utf8, prefix - utf8);
        if (!before_caret) return;
        const auto caret = static_cast<uint32_t>(before_caret->size());
        clear_cancel();
        client_->set_marked_text(std::nullopt, *text, {caret, caret});
        update_geometry();
    }

    bool key(GdkEvent* event) {
        const auto type = gdk_event_get_event_type(event);
        if (!focused_ || (type != GDK_KEY_PRESS && type != GDK_KEY_RELEASE)) return false;
        const bool escape = type == GDK_KEY_PRESS && gdk_key_event_get_keyval(event) == GDK_KEY_Escape;
        const bool cancel = escape && client_->composing();
        update_geometry();
        if (!focused_) return false;
        const bool handled = gtk_im_context_filter_keypress(context_, event);
        if (cancel) {
            if (focused_ && (!handled || cancel_idle_)) cancel_composition();
            return true;
        }
        if (handled || !focused_ || type != GDK_KEY_PRESS) return handled;
        if (gdk_event_get_modifier_state(event) & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK)) return false;
        switch (gdk_key_event_get_keyval(event)) {
        case GDK_KEY_Return:
        case GDK_KEY_KP_Enter: client_->insert_newline(); break;
        case GDK_KEY_BackSpace: client_->delete_backward(); break;
        case GDK_KEY_Delete:
        case GDK_KEY_KP_Delete: client_->delete_forward(); break;
        default: return false;
        }
        update_geometry();
        return true;
    }

    GtkWidget* widget_;
    GtkWidget* root_;
    std::shared_ptr<const ui::TextInputClient> client_;
    GtkIMContext* context_;
    GtkEventController* keys_ = nullptr;
    guint cancel_idle_ = 0;
    bool focused_ = false;
    bool resetting_ = false;
    bool was_focusable_;
};

} // namespace
#endif

struct Gtk4NativeHost::Impl {
    struct Spring {
        float value = 0;
        float velocity = 0;
        float target = 0;

        void step() {
            const float acceleration = (target - value) * kSpringStiffness - velocity * kSpringDamping;
            velocity += acceleration * kFrameSeconds;
            value += velocity * kFrameSeconds;
            if (std::abs(target - value) < 0.0001f && std::abs(velocity) < 0.001f) {
                value = target;
                velocity = 0;
            }
        }

        [[nodiscard]] bool moving() const noexcept {
            return std::abs(target - value) >= 0.0001f || std::abs(velocity) >= 0.001f;
        }
    };

    struct GpuAttachment {
        Gtk4GpuFrame frame;
        Gtk4GpuSurface state;
#if defined(KOVA_HAVE_GTK4)
        std::shared_ptr<GdkTexture> texture;
#endif
    };

    struct NodeState {
        HostNode node;
        std::array<Spring, 9> springs;
        std::array<float, 2> mount_scroll{};
        bool has_composite = false;
        uint32_t paint_order = 0;
        std::optional<GpuAttachment> gpu;
        std::shared_ptr<const ui::TextInputClient> text_input;
        bool native_focus = false;
        bool native_marked = false;
        bool shape_dirty = false;
        uint8_t native_dirty = 0;

        [[nodiscard]] Composite presented_composite() const {
            std::array<float, 9> fields{};
            for (size_t i = 0; i < fields.size(); ++i) fields[i] = springs[i].value;
            return composite_from_fields(fields);
        }
    };

    struct TextUpdate {
        std::string text;
        uint32_t font_token;
        float font_size;
    };

    explicit Impl(Viewport initial) : view_size(initial) {
        if (!valid_viewport(initial)) throw std::invalid_argument("invalid GTK4 host viewport");
#if defined(KOVA_HAVE_GTK4)
        portal_backend = make_gtk4_portal_backend();
#endif
    }

    ~Impl() {
#if defined(KOVA_HAVE_GTK4)
        native_shutdown();
#endif
    }

    Viewport view_size;
    NodeId root_id = ui::kNoNode;
    std::unordered_map<NodeId, NodeState> nodes;
    std::shared_ptr<ui::VirtualAccessibilityScene> accessibility_scene;
    std::map<NodeId, GskLayer> layers;
    HostStats stats;
    uint64_t next_gsk_render_id = 1;
    uint64_t next_gpu_frame = 1;
    int64_t pending_frame_ns = 0;
    mutable std::mutex text_mutex;
#if defined(KOVA_HAVE_GTK4)
    using TextKey = std::tuple<std::string, uint32_t, float, float, bool>;
    mutable std::list<TextKey> text_recency;
    mutable std::map<TextKey, std::pair<std::shared_ptr<const Gtk4PreparedText>,
                                       std::list<TextKey>::iterator>> text_cache;
#else
    mutable ui::ShapedTextCache text_cache{512};
#endif
    static constexpr uint8_t kNativeTextDirty = 1u << 0;
    static constexpr uint8_t kNativeBoundsDirty = 1u << 1;
    static constexpr uint8_t kNativePaintDirty = 1u << 2;
    static constexpr uint8_t kNativeCompositeDirty = 1u << 3;
    std::vector<NodeId> shape_dirty;
    std::unordered_map<NodeId, TextUpdate> deferred_text;
    std::optional<NodeId> explicit_focus;
    std::optional<NodeId> explicit_marked;
    std::shared_ptr<Gtk4PortalBackend> portal_backend;
    std::string confirmation_prompt;
    std::function<void(ui::AgentDecision)> confirmation_resolution;

    void advance_clock(int64_t elapsed_ns) {
        if (elapsed_ns < 0) throw std::invalid_argument("negative GTK4 frame interval");
        pending_frame_ns += elapsed_ns;
        if (pending_frame_ns < kFrameNanoseconds) return;
        while (pending_frame_ns >= kFrameNanoseconds) {
            pending_frame_ns -= kFrameNanoseconds;
            step_all_springs();
        }
#if defined(KOVA_HAVE_GTK4)
        native_sync_composites();
#endif
    }

    [[nodiscard]] NodeState& require(NodeId id) {
        if (id == ui::kNoNode) throw std::out_of_range("GTK4 host node ID is zero");
        const auto found = nodes.find(id);
        if (found == nodes.end()) throw std::out_of_range("unknown GTK4 host node");
        return found->second;
    }

    [[nodiscard]] const NodeState& require(NodeId id) const {
        if (id == ui::kNoNode) throw std::out_of_range("GTK4 host node ID is zero");
        const auto found = nodes.find(id);
        if (found == nodes.end()) throw std::out_of_range("unknown GTK4 host node");
        return found->second;
    }

    void count_tier(DirtyTier tier) {
        ++stats.dirty_ops[tier_index(tier)];
    }

    void mark_shape_dirty(NodeState& state) {
        if (!state.shape_dirty) {
            state.shape_dirty = true;
            shape_dirty.push_back(state.node.id);
        }
    }

    void select_gpu_backing(GpuAttachment& attachment) const {
        const auto& frame = attachment.frame;
#if defined(KOVA_HAVE_GTK4)
#if GTK_CHECK_VERSION(4, 14, 0)
        if (native_initialized && frame.dmabuf) {
            auto* display = gtk_widget_get_display(native_window_widget);
            if (auto* texture = dmabuf_texture(display, frame, *frame.dmabuf)) {
                attachment.texture.reset(texture, g_object_unref);
                attachment.state.backing = Gtk4GpuBacking::Dmabuf;
                return;
            }
        }
#endif
        if (attachment.state.backing == Gtk4GpuBacking::Memory) return;
        if (frame.memory) {
            attachment.texture.reset(memory_texture(frame, *frame.memory), g_object_unref);
        } else {
            attachment.texture.reset();
        }
#endif
        attachment.state.backing = frame.memory ? Gtk4GpuBacking::Memory : Gtk4GpuBacking::Unavailable;
    }

    std::shared_ptr<const Gtk4PreparedText> prepare_text(std::string_view text, uint32_t token,
                                                        float size, float width, bool tabular) const {
#if defined(KOVA_HAVE_GTK4)
        TextKey key{std::string(text), token, size, width, tabular};
        {
            const std::lock_guard lock(text_mutex);
            if (auto found = text_cache.find(key); found != text_cache.end()) {
                text_recency.splice(text_recency.end(), text_recency, found->second.second);
                return found->second.first;
            }
        }
        auto prepared = std::make_shared<const Gtk4PreparedText>(
            pango_prepare(text, token, size, width, tabular));
        const std::lock_guard lock(text_mutex);
        auto [found, inserted] = text_cache.try_emplace(key, prepared, text_recency.end());
        if (inserted) {
            text_recency.push_back(std::move(key));
            found->second.second = std::prev(text_recency.end());
            if (text_cache.size() > 512) {
                text_cache.erase(text_recency.front());
                text_recency.pop_front();
            }
        }
        return found->second.first;
#else
        (void)tabular;
        const std::lock_guard lock(text_mutex);
        const auto shaped = text_cache.measure(text, token, size, width);
        return std::make_shared<const Gtk4PreparedText>(Gtk4PreparedText{
            .measurement = {shaped.w, shaped.h, static_cast<uint32_t>(
                std::min<size_t>(shaped.lines, std::numeric_limits<uint32_t>::max()))},
        });
#endif
    }

    void update_text_shape(NodeState& state) {
        const auto& node = state.node;
        if (node.primitive != PrimitiveKind::Text && node.primitive != PrimitiveKind::Input) {
            state.node.text_measurement = {};
            return;
        }
        const float width = std::max(0.0f, node.bounds.w - 2 * node.border_width);
        state.node.text_measurement = prepare_text(node.text, node.font_token, node.font_size,
                                                   width, node.tabular_nums)->measurement;
    }

    void refresh_layer_ids(NodeId id, NodeId inherited) {
        auto& state = require(id);
        NodeId effective = inherited;
        if (state.node.repaint_boundary) {
            const auto layer = layers.find(id);
            if (layer == layers.end()) throw std::logic_error("missing GTK4 repaint layer");
            layer->second.parent_layer = inherited;
            effective = id;
        }
        state.node.repaint_layer = effective;
        state.node.gsk_render_node_id = ui::kNoNode;
        if (effective != ui::kNoNode) {
            const auto layer = layers.find(effective);
            if (layer == layers.end()) throw std::logic_error("broken GTK4 repaint layer");
            state.node.gsk_render_node_id = layer->second.render_node_id;
        }
        for (const NodeId child : state.node.children) refresh_layer_ids(child, effective);
    }

    void assign_layers(NodeId id, NodeId inherited) {
        auto& state = require(id);
        if (state.node.repaint_boundary) {
            auto layer = layers.find(id);
            if (layer == layers.end()) {
                GskLayer created;
                created.boundary = id;
                created.parent_layer = inherited;
                created.render_node_id = next_gsk_render_id++;
                ++stats.gsk_nodes_created;
                layer = layers.emplace(id, created).first;
            } else {
                layer->second.parent_layer = inherited;
            }
            inherited = id;
        }
        state.node.repaint_layer = inherited;
        state.node.gsk_render_node_id = ui::kNoNode;
        if (inherited != ui::kNoNode) {
            const auto layer = layers.find(inherited);
            if (layer == layers.end()) throw std::logic_error("broken GTK4 repaint layer");
            state.node.gsk_render_node_id = layer->second.render_node_id;
        }
        for (const NodeId child : state.node.children) assign_layers(child, inherited);
    }

    void invalidate_layer(NodeId boundary) {
        if (boundary == ui::kNoNode) return;
        auto layer = layers.find(boundary);
        if (layer == layers.end()) throw std::logic_error("invalid GTK4 repaint layer");
        ++layer->second.invalidations;
        ++layer->second.generation;
        layer->second.render_node_id = next_gsk_render_id++;
        ++stats.gsk_invalidations;
        ++stats.gsk_nodes_created;
        refresh_layer_ids(boundary, layer->second.parent_layer);
    }

    void invalidate_effective_layer(NodeId id) {
        const auto& state = require(id);
        invalidate_layer(state.node.repaint_layer);
    }

    void set_composite(NodeState& state, const Composite& composite, uint8_t scroll_flags) {
        auto values = composite_fields(composite);
        const auto previous_scroll = std::exchange(state.mount_scroll,
                                                   {composite.scroll_x, composite.scroll_y});
        constexpr std::array axis_flags{KOVA_MOUNT_SCROLL_X_CHANGED, KOVA_MOUNT_SCROLL_Y_CHANGED};
        // Honor explicit scroll writes. For older batches, infer writes from
        // changes to the last mount offsets.
        for (size_t axis = 0; axis < state.mount_scroll.size(); ++axis) {
            const bool changed = (scroll_flags & KOVA_MOUNT_HAS_SCROLL_FLAGS)
                ? (scroll_flags & axis_flags[axis]) != 0
                : state.mount_scroll[axis] != previous_scroll[axis];
            if (state.has_composite && !changed) {
                values[7 + axis] = state.springs[7 + axis].value;
            }
        }
        if (!state.has_composite) {
            for (size_t i = 0; i < values.size(); ++i) {
                state.springs[i].value = values[i];
                state.springs[i].target = values[i];
                state.springs[i].velocity = 0;
            }
            state.has_composite = true;
        } else {
            for (size_t i = 0; i < values.size(); ++i) {
                state.springs[i].target = values[i];
            }
            // Scrolling is input, not an animation. It must be visible on the
            // frame that delivered SetComposite.
            for (size_t i = 7; i < 9; ++i) {
                state.springs[i].value = values[i];
                state.springs[i].velocity = 0;
            }
        }
        state.node.composite = composite_from_fields(values);
        ++state.node.composite_revision;
    }

    void enable_repaint_layer(NodeId id) {
        auto& state = require(id);
        if (state.node.repaint_boundary) return;
        const NodeId inherited = state.node.parent == ui::kNoNode
            ? ui::kNoNode
            : require(state.node.parent).node.repaint_layer;
        state.node.repaint_boundary = true;
        state.node.boundary_flags |= ui::BOUNDARY_REPAINT_LAYER;
        assign_layers(id, inherited);
        invalidate_layer(inherited);
    }

    void disable_repaint_layer(NodeId id) {
        auto& state = require(id);
        if (!state.node.repaint_boundary) return;
        const NodeId inherited = state.node.parent == ui::kNoNode
            ? ui::kNoNode
            : require(state.node.parent).node.repaint_layer;
        layers.erase(id);
        state.node.repaint_boundary = false;
        state.node.boundary_flags &= static_cast<uint8_t>(~ui::BOUNDARY_REPAINT_LAYER);
        assign_layers(id, inherited);
        invalidate_layer(inherited);
    }

    void collect_subtree(NodeId id, std::vector<NodeId>& out) const {
        const auto& state = require(id);
        out.push_back(id);
        for (const NodeId child : state.node.children) collect_subtree(child, out);
    }

    void erase_subtree(NodeId id) {
        std::vector<NodeId> removed;
        collect_subtree(id, removed);
#if defined(KOVA_HAVE_GTK4)
        if (native_initialized) {
            structural_dirty = true;
            for (const NodeId node : removed) native_destroy_node(node);
        }
#endif
        for (const NodeId node : removed) layers.erase(node);
        for (const NodeId node : removed) {
            deferred_text.erase(node);
            if (explicit_focus == node) explicit_focus.reset();
            if (explicit_marked == node) explicit_marked.reset();
            nodes.erase(node);
        }
    }

    void insert_child(NodeState& parent, NodeId id, NodeId before) {
        if (before == ui::kNoNode) {
            parent.node.children.push_back(id);
            return;
        }
        const auto position = std::find(parent.node.children.begin(), parent.node.children.end(), before);
        if (position == parent.node.children.end()) {
            throw std::invalid_argument("GTK4 host sibling placement is invalid");
        }
        parent.node.children.insert(position, id);
    }

    void apply_create(const KovaMountOp& op, const MountBatch& batch) {
        const auto& create = op.payload.create;
        if (op.node_id == ui::kNoNode || nodes.contains(op.node_id)) {
            throw std::invalid_argument("GTK4 host node ID is invalid or duplicated");
        }
        if (create.primitive > static_cast<uint8_t>(PrimitiveKind::Overlay) ||
            !ui::valid_role(static_cast<Role>(create.role)) ||
            (create.boundary_flags & static_cast<uint8_t>(~(
                ui::BOUNDARY_RELAYOUT_RIGID | ui::BOUNDARY_REPAINT_LAYER))) != 0) {
            throw std::invalid_argument("invalid GTK4 host node metadata");
        }

        NodeState state;
        state.node.id = op.node_id;
        state.node.parent = create.placement.parent;
        state.node.primitive = static_cast<PrimitiveKind>(create.primitive);
        state.node.role = static_cast<Role>(create.role);
        state.node.name = batch.string(create.name);
        state.node.accessibility = ui::mount_accessibility(batch, create);
        state.node.boundary_flags = create.boundary_flags;
        state.node.repaint_boundary = (create.boundary_flags & ui::BOUNDARY_REPAINT_LAYER) != 0;
        const auto initial_composite = composite_fields(state.node.composite);
        for (size_t i = 0; i < initial_composite.size(); ++i) {
            state.springs[i].value = initial_composite[i];
            state.springs[i].target = initial_composite[i];
        }

        NodeId inherited = ui::kNoNode;
        if (create.placement.parent == ui::kNoNode) {
            if (root_id != ui::kNoNode) throw std::invalid_argument("GTK4 host already has a root");
            root_id = op.node_id;
        } else {
            auto parent = nodes.find(create.placement.parent);
            if (parent == nodes.end()) throw std::invalid_argument("unknown GTK4 host parent");
            if (create.placement.before != ui::kNoNode &&
                std::find(parent->second.node.children.begin(), parent->second.node.children.end(),
                          create.placement.before) == parent->second.node.children.end()) {
                throw std::invalid_argument("unknown GTK4 host sibling");
            }
            inherited = parent->second.node.repaint_layer;
        }

        nodes.emplace(op.node_id, std::move(state));
        if (create.placement.parent != ui::kNoNode) {
            insert_child(nodes.at(create.placement.parent), op.node_id, create.placement.before);
        }
        assign_layers(op.node_id, inherited);
        invalidate_layer(inherited);
#if defined(KOVA_HAVE_GTK4)
        if (native_initialized) native_mark_created(op.node_id);
#endif
        ++stats.creates;
    }

    void apply_move(const KovaMountOp& op) {
        auto& state = require(op.node_id);
        const auto& move = op.payload.move;
        if (state.node.parent != move.parent) {
            throw std::invalid_argument("GTK4 host moves must stay within one parent");
        }
        if (move.before == op.node_id) throw std::invalid_argument("GTK4 host move targets itself");
        if (move.parent == ui::kNoNode) {
            throw std::invalid_argument("GTK4 host cannot reorder the root");
        }
        auto& parent = require(move.parent);
        auto& siblings = parent.node.children;
        if (move.before != ui::kNoNode &&
            std::find(siblings.begin(), siblings.end(), move.before) == siblings.end()) {
            throw std::invalid_argument("GTK4 host move sibling is invalid");
        }
        const auto current = std::find(siblings.begin(), siblings.end(), op.node_id);
        if (current == siblings.end()) throw std::logic_error("GTK4 host parent link is broken");
        siblings.erase(current);
        insert_child(parent, op.node_id, move.before);
        invalidate_layer(parent.node.repaint_layer);
#if defined(KOVA_HAVE_GTK4)
        if (native_initialized) structural_dirty = true;
#endif
        ++stats.moves;
    }

    void apply_remove(const KovaMountOp& op) {
        auto& state = require(op.node_id);
        const NodeId parent = state.node.parent;
        NodeId parent_layer = ui::kNoNode;
        if (parent == ui::kNoNode) {
            if (root_id != op.node_id) throw std::logic_error("GTK4 host root link is broken");
        } else {
            auto& parent_state = require(parent);
            parent_layer = parent_state.node.repaint_layer;
            auto& siblings = parent_state.node.children;
            const auto found = std::find(siblings.begin(), siblings.end(), op.node_id);
            if (found == siblings.end()) throw std::logic_error("GTK4 host parent link is broken");
            siblings.erase(found);
        }
        invalidate_layer(parent_layer);
        erase_subtree(op.node_id);
        if (root_id == op.node_id) root_id = ui::kNoNode;
        ++stats.removes;
    }

    void apply_set_bounds(const KovaMountOp& op) {
        const auto& bounds = op.payload.bounds;
        if (!valid_rect(bounds.rect) || !std::isfinite(bounds.border_width) ||
            bounds.border_width < 0) {
            throw std::invalid_argument("invalid GTK4 host bounds");
        }
        auto& state = require(op.node_id);
        state.node.bounds = bounds.rect;
#if defined(KOVA_HAVE_GTK4)
        if (native_initialized && state.node.border_width != bounds.border_width) {
            mark_native_dirty(state, kNativePaintDirty);
        }
        if (native_initialized && state.paint_order != bounds.paint_order) structural_dirty = true;
#endif
        state.paint_order = bounds.paint_order;
        state.node.border_width = bounds.border_width;
        ++state.node.paint_revision;
        mark_shape_dirty(state);
        invalidate_effective_layer(op.node_id);
#if defined(KOVA_HAVE_GTK4)
        if (native_initialized) mark_native_dirty(state, kNativeBoundsDirty);
#endif
        ++stats.bounds;
    }

    void apply_set_text(const KovaMountOp& op, const MountBatch& batch) {
        const auto& text = op.payload.text;
        if (!std::isfinite(text.font_size) || text.font_size <= 0) {
            throw std::invalid_argument("invalid GTK4 host font size");
        }
        auto& state = require(op.node_id);
        TextUpdate update{std::string(batch.string(text.text)), text.font_token, text.font_size};
        if (state.node.primitive == PrimitiveKind::Input && is_editing(state)) {
            deferred_text.insert_or_assign(op.node_id, std::move(update));
        } else {
            deferred_text.erase(op.node_id);
            set_text(state, std::move(update));
        }
        ++stats.texts;
    }

    bool is_editing(const NodeState& state) const noexcept {
        return state.native_focus || state.native_marked ||
               explicit_focus == state.node.id || explicit_marked == state.node.id;
    }

    void set_text(NodeState& state, TextUpdate update) {
        const auto id = state.node.id;
        state.node.text = std::move(update.text);
        state.node.font_token = update.font_token;
        state.node.font_size = update.font_size;
        ++state.node.paint_revision;
        mark_shape_dirty(state);
        invalidate_effective_layer(id);
#if defined(KOVA_HAVE_GTK4)
        if (native_initialized) mark_native_dirty(state, kNativeTextDirty);
#endif
    }

    void flush_deferred_text() {
        for (auto it = deferred_text.begin(); it != deferred_text.end();) {
            auto& state = require(it->first);
            if (is_editing(state)) {
                ++it;
                continue;
            }
            set_text(state, std::move(it->second));
            it = deferred_text.erase(it);
        }
        finish_batch();
    }

    void apply_set_paint(const KovaMountOp& op) {
        const auto& paint = op.payload.paint;
        if (!valid_paint(paint)) throw std::invalid_argument("invalid GTK4 host paint");
        auto& state = require(op.node_id);
        state.node.paint = paint;
        ++state.node.paint_revision;
        invalidate_effective_layer(op.node_id);
#if defined(KOVA_HAVE_GTK4)
        if (native_initialized) mark_native_dirty(state, kNativePaintDirty);
#endif
        ++stats.paints;
    }

    void apply_set_repaint_layer(const KovaMountOp& op) {
        if (op.payload.repaint_layer > 1) {
            throw std::invalid_argument("invalid GTK4 repaint layer flag");
        }
        if (op.payload.repaint_layer != 0) enable_repaint_layer(op.node_id);
        else disable_repaint_layer(op.node_id);
#if defined(KOVA_HAVE_GTK4)
        const auto found = native_nodes.find(op.node_id);
        if (found != native_nodes.end()) {
            native_set_repaint_layer(*found->second.mount, op.payload.repaint_layer != 0);
        }
#endif
        ++stats.repaint_layers;
    }

    void apply_set_composite(const KovaMountOp& op) {
        const auto& composite = op.payload.composite;
        if (!valid_composite(composite)) throw std::invalid_argument("invalid GTK4 host composite");
        auto& state = require(op.node_id);
        set_composite(state, composite, op.reserved[0]);
        if (state.node.repaint_layer != ui::kNoNode) ++stats.gsk_reuses;
#if defined(KOVA_HAVE_GTK4)
        if (native_initialized) mark_native_dirty(state, kNativeCompositeDirty);
#endif
        ++stats.composites;
    }

    void apply_batch(const MountBatch& batch) {
        if (batch.virtual_accessibility()) accessibility_scene = batch.virtual_accessibility();
#if defined(KOVA_HAVE_GTK4)
        ++virtual_revision;
#endif
        ++stats.batches;
        stats.ops += batch.size();
        for (uint32_t i = 0; i < batch.size(); ++i) {
            const auto op = batch.op(i);
            switch (static_cast<ui::MountOpcode>(op.opcode)) {
            case ui::MountOpcode::CreateNode:
                count_tier(DirtyTier::DIRTY_TREE);
                apply_create(op, batch);
                break;
            case ui::MountOpcode::RemoveNode:
                count_tier(DirtyTier::DIRTY_TREE);
                apply_remove(op);
                break;
            case ui::MountOpcode::MoveNode:
                count_tier(DirtyTier::DIRTY_TREE);
                apply_move(op);
                break;
            case ui::MountOpcode::SetComposite:
                count_tier(DirtyTier::DIRTY_COMPOSITE);
                apply_set_composite(op);
                break;
            case ui::MountOpcode::SetPaint:
                count_tier(DirtyTier::DIRTY_PAINT);
                apply_set_paint(op);
                break;
            case ui::MountOpcode::SetBounds:
                count_tier(DirtyTier::DIRTY_LAYOUT);
                apply_set_bounds(op);
                break;
            case ui::MountOpcode::SetText:
                count_tier(DirtyTier::DIRTY_LAYOUT);
                apply_set_text(op, batch);
                break;
            case ui::MountOpcode::SetRepaintLayer:
                count_tier(DirtyTier::DIRTY_PAINT);
                apply_set_repaint_layer(op);
                break;
            case ui::MountOpcode::SetName: {
                count_tier(DirtyTier::DIRTY_PAINT);
                auto& name = require(op.node_id).node.name;
                name = batch.string(op.payload.name);
#if defined(KOVA_HAVE_GTK4)
                if (const auto native = native_nodes.find(op.node_id); native != native_nodes.end())
                    gtk_accessible_update_property(GTK_ACCESSIBLE(native->second.widget),
                        GTK_ACCESSIBLE_PROPERTY_LABEL, name.empty() ? nullptr : name.c_str(), -1);
#endif
                break;
            }
            case ui::MountOpcode::SetTextSpans: {
                count_tier(DirtyTier::DIRTY_PAINT);
                auto& state = require(op.node_id);
                state.node.text_spans = batch.text_spans(op.payload.text_spans);
#if defined(KOVA_HAVE_GTK4)
                if (native_initialized) mark_native_dirty(state, kNativeTextDirty);
#endif
                break;
            }
            default:
                throw std::invalid_argument("unknown GTK4 host mount opcode");
            }
        }
        finish_batch();
    }

    void finish_batch() {
        for (const auto id : shape_dirty) {
            if (const auto found = nodes.find(id); found != nodes.end() && found->second.shape_dirty) {
                found->second.shape_dirty = false;
                update_text_shape(found->second);
            }
        }
        shape_dirty.clear();
#if defined(KOVA_HAVE_GTK4)
        native_sync_batch();
#endif
    }

    AccessibilityNode accessibility(NodeId id) const {
        const auto& state = require(id);
        AccessibilityNode result;
        result.id = id;
        result.role = accessible_role_for(state.node.role);
        result.name = state.node.name;
        result.bounds = state.node.bounds;
        result.metadata = state.node.accessibility;
        result.children.reserve(state.node.children.size());
        for (const NodeId child : state.node.children) result.children.push_back(accessibility(child));
        if (accessibility_scene) result.fragments = accessibility_scene->project(id);
        return result;
    }

    void step_all_springs() {
        for (auto& [id, state] : nodes) {
            (void)id;
            for (auto& spring : state.springs) spring.step();
        }
        ++stats.frame_steps;
    }

#if defined(KOVA_HAVE_GTK4)
    std::function<void(NodeId, ui::ScrollAxis, float)> native_scroll_handler;

    struct NativeNode {
        struct ScrollAxis {
            NativeNode* node = nullptr;
            size_t index = 0;
            GtkAdjustment* adjustment = nullptr;
            gulong notify_handler = 0;
            gulong changed_handler = 0;
            gulong value_handler = 0;
            bool setting = false;
            double effective = 0;
        };

        GtkWidget* widget = nullptr;
        GtkWidget* surface = nullptr;
        KovaGtkMount* mount = nullptr;
        GtkCssProvider* paint_provider = nullptr;
        GtkCssProvider* font_provider = nullptr;
        std::string style_class;
        std::string applied_css;
        ui::Hatch<ui::Gtk4View> hatch;
        Impl* host = nullptr;
        NodeId id = ui::kNoNode;
        GtkEventController* focus_controller = nullptr;
        std::shared_ptr<GtkSurfaceInput> text_input;
        std::array<ScrollAxis, 2> scroll;
    };

    GtkWidget* native_window_widget = nullptr;
    GtkWidget* native_box_widget = nullptr;
    GtkWidget* native_overlay_widget = nullptr;
    GtkWidget* native_confirmation = nullptr;
    GtkWidget* native_root_widget = nullptr;
    KovaGtkVirtualLayer* virtual_layer = nullptr;
    std::map<std::pair<NodeId, std::string>, GtkWidget*> virtual_widgets;
    uint64_t virtual_revision = 1, virtual_published_revision = 0;
    bool inspecting_virtual = false;
    std::unordered_map<NodeId, NativeNode> native_nodes;
    std::unordered_map<NodeId, std::unique_ptr<GtkGpuMount>> gpu_mounts;
    ui::HatchRegistry hatches;
    ui::Hatch<ui::Gtk4View> root_hatch;
    std::vector<NodeId> native_dirty_nodes;
    bool structural_dirty = false;

    void mark_native_dirty(NodeState& state, uint8_t mask) {
        if (state.native_dirty == 0) native_dirty_nodes.push_back(state.node.id);
        state.native_dirty |= mask;
    }
    guint native_tick_id = 0;
    guint flush_text_id = 0;
    int64_t last_tick_microseconds = 0;
    bool native_initialized = false;

    void schedule_text_flush() {
        if (deferred_text.empty() || flush_text_id) return;
        // GTK can publish the final preedit and commit in the same event.
        // Wait for the event to finish before reconciling queued model text.
        flush_text_id = g_idle_add(+[](gpointer data) -> gboolean {
            auto& host = *static_cast<Impl*>(data);
            host.flush_text_id = 0;
            host.flush_deferred_text();
            return G_SOURCE_REMOVE;
        }, this);
    }

    void native_connect_editor(NativeNode& native) {
        auto* focus = gtk_event_controller_focus_new();
        native.focus_controller = focus;
        g_signal_connect(focus, "enter", G_CALLBACK(+[](GtkEventControllerFocus*, gpointer data) {
            auto& native = *static_cast<NativeNode*>(data);
            native.host->require(native.id).native_focus = true;
        }), &native);
        g_signal_connect(focus, "leave", G_CALLBACK(+[](GtkEventControllerFocus*, gpointer data) {
            auto& native = *static_cast<NativeNode*>(data);
            native.host->require(native.id).native_focus = false;
            native.host->schedule_text_flush();
        }), &native);
        gtk_widget_add_controller(native.widget, focus);

        // GtkEntry delegates to GtkText, which provides the GtkIMContext
        // commit, cursor and surrounding-text handlers. GTK selects the
        // Wayland text-input-v3 IM module when the compositor supports it.
        auto* editor = gtk_editable_get_delegate(GTK_EDITABLE(native.widget));
        g_signal_connect(editor, "preedit-changed", G_CALLBACK(+[](GtkText*, const char* preedit,
                                                                  gpointer data) {
            auto& native = *static_cast<NativeNode*>(data);
            auto& state = native.host->require(native.id);
            state.native_marked = preedit && *preedit;
            if (!state.native_marked) native.host->schedule_text_flush();
        }), &native);
    }

    static GtkAdjustment* scroll_adjustment(GtkWidget* widget, size_t axis) {
        auto* scroll = GTK_SCROLLED_WINDOW(widget);
        return axis == 0 ? gtk_scrolled_window_get_hadjustment(scroll)
                         : gtk_scrolled_window_get_vadjustment(scroll);
    }

    void native_apply_scroll(NativeNode& native, size_t axis) {
        auto& binding = native.scroll[axis];
        const auto requested = require(native.id).springs[7 + axis].value;
        binding.setting = true;
        gtk_adjustment_set_value(binding.adjustment, requested);
        binding.effective = gtk_adjustment_get_value(binding.adjustment);
        binding.setting = false;
    }

    static void native_disconnect_adjustment(NativeNode::ScrollAxis& binding) {
        if (!binding.adjustment) return;
        g_signal_handler_disconnect(binding.adjustment, binding.changed_handler);
        g_signal_handler_disconnect(binding.adjustment, binding.value_handler);
        g_clear_object(&binding.adjustment);
    }

    void native_bind_adjustment(NativeNode::ScrollAxis& binding) {
        auto& native = *binding.node;
        auto* adjustment = scroll_adjustment(native.widget, binding.index);
        if (adjustment == binding.adjustment) return;

        native_disconnect_adjustment(binding);
        binding.adjustment = GTK_ADJUSTMENT(g_object_ref(adjustment));
        binding.changed_handler = g_signal_connect(adjustment, "changed", G_CALLBACK(+[](GtkAdjustment*,
                                                                                         gpointer data) {
            auto& binding = *static_cast<NativeNode::ScrollAxis*>(data);
            auto& native = *binding.node;
            // GTK emits changed before value-changed when layout configures
            // the range. Reapply the requested offset and record the clamp.
            native.host->native_apply_scroll(native, binding.index);
        }), &binding);
        binding.value_handler = g_signal_connect(adjustment, "value-changed", G_CALLBACK(+[](GtkAdjustment* adjustment,
                                                                                             gpointer data) {
            auto& binding = *static_cast<NativeNode::ScrollAxis*>(data);
            const auto value = gtk_adjustment_get_value(adjustment);
            if (binding.setting || value == binding.effective) return;
            binding.effective = value;
            auto& native = *binding.node;
            auto& state = native.host->require(native.id);
            const auto offset = static_cast<float>(value);
            auto& spring = state.springs[7 + binding.index];
            spring.value = spring.target = offset;
            if (binding.index == 0) state.node.composite.scroll_x = offset;
            else state.node.composite.scroll_y = offset;
            if (native.host->native_scroll_handler) {
                const auto axis = binding.index == 0 ? ui::ScrollAxis::X : ui::ScrollAxis::Y;
                native.host->native_scroll_handler(native.id, axis, offset);
            }
        }), &binding);
        native_apply_scroll(native, binding.index);
    }

    void native_connect_scroll(NativeNode& native) {
        for (size_t axis = 0; axis < native.scroll.size(); ++axis) {
            auto& binding = native.scroll[axis];
            binding.node = &native;
            binding.index = axis;
            binding.notify_handler = g_signal_connect(
                native.widget, axis == 0 ? "notify::hadjustment" : "notify::vadjustment",
                G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) {
                    auto& binding = *static_cast<NativeNode::ScrollAxis*>(data);
                    binding.node->host->native_bind_adjustment(binding);
                }), &binding);
            native_bind_adjustment(binding);
        }
    }

    void native_show_confirmation() {
        auto* banner = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(banner, "osd");
        gtk_widget_set_halign(banner, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(banner, GTK_ALIGN_START);
        gtk_widget_set_margin_top(banner, 12);
        auto* label = gtk_label_new(confirmation_prompt.c_str());
        gtk_label_set_wrap(GTK_LABEL(label), TRUE);
        gtk_box_append(GTK_BOX(banner), label);
        auto* deny = gtk_button_new_with_label("Deny");
        auto* allow = gtk_button_new_with_label("Allow");
        for (auto* button : {deny, allow}) {
            gtk_widget_set_focusable(button, FALSE);
            gtk_widget_set_focus_on_click(button, FALSE);
            gtk_box_append(GTK_BOX(banner), button);
        }
        g_signal_connect(deny, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
            static_cast<Impl*>(data)->finish_confirmation(ui::AgentDecision::Deny);
        }), this);
        g_signal_connect(allow, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
            static_cast<Impl*>(data)->finish_confirmation(ui::AgentDecision::Allow);
        }), this);
        native_confirmation = banner;
        gtk_overlay_add_overlay(GTK_OVERLAY(native_overlay_widget), banner);
    }

    static GtkAccessibleRole native_role(Role role) {
        switch (role) {
        case Role::None: return GTK_ACCESSIBLE_ROLE_NONE;
        case Role::Group: return GTK_ACCESSIBLE_ROLE_GROUP;
        case Role::Heading: return GTK_ACCESSIBLE_ROLE_HEADING;
        case Role::Text: return GTK_ACCESSIBLE_ROLE_LABEL;
        case Role::Button: return GTK_ACCESSIBLE_ROLE_BUTTON;
        case Role::Link: return GTK_ACCESSIBLE_ROLE_LINK;
        case Role::Image: return GTK_ACCESSIBLE_ROLE_IMG;
        case Role::List: return GTK_ACCESSIBLE_ROLE_LIST;
        case Role::ListItem: return GTK_ACCESSIBLE_ROLE_LIST_ITEM;
        case Role::Option: return GTK_ACCESSIBLE_ROLE_OPTION;
        case Role::TextBox: return GTK_ACCESSIBLE_ROLE_TEXT_BOX;
        case Role::Dialog: return GTK_ACCESSIBLE_ROLE_DIALOG;
        case Role::Status: return GTK_ACCESSIBLE_ROLE_STATUS;
        case Role::Menu: return GTK_ACCESSIBLE_ROLE_MENU;
        case Role::MenuItem: return GTK_ACCESSIBLE_ROLE_MENU_ITEM;
        case Role::TabList: return GTK_ACCESSIBLE_ROLE_TAB_LIST;
        case Role::Tab: return GTK_ACCESSIBLE_ROLE_TAB;
        case Role::TabPanel: return GTK_ACCESSIBLE_ROLE_TAB_PANEL;
        case Role::Tree: return GTK_ACCESSIBLE_ROLE_TREE;
        case Role::TreeItem: return GTK_ACCESSIBLE_ROLE_TREE_ITEM;
        case Role::Table: return GTK_ACCESSIBLE_ROLE_TABLE;
        case Role::Row: return GTK_ACCESSIBLE_ROLE_ROW;
        case Role::Cell: return GTK_ACCESSIBLE_ROLE_CELL;
        case Role::ColumnHeader: return GTK_ACCESSIBLE_ROLE_COLUMN_HEADER;
        case Role::Separator: return GTK_ACCESSIBLE_ROLE_SEPARATOR;
        case Role::Paragraph:
#if GTK_CHECK_VERSION(4, 14, 0)
            return GTK_ACCESSIBLE_ROLE_PARAGRAPH;
#else
            return GTK_ACCESSIBLE_ROLE_LABEL;
#endif
        }
        return GTK_ACCESSIBLE_ROLE_NONE;
    }

    void native_refresh_virtual(bool demand) noexcept {
        if (!native_initialized || inspecting_virtual) return;
        const auto scene = accessibility_scene;
        if (!virtual_layer && (!scene || scene->empty())) return;
        struct InspectGuard {
            bool& inspecting;
            ~InspectGuard() { inspecting = false; }
        } guard{inspecting_virtual};
        inspecting_virtual = true;
        try {
            const auto revision = virtual_revision;
            const bool was_active = scene && scene->active();
            const bool visible = scene && !scene->empty();
            if (demand && visible) scene->set_active(true);
            if (revision != virtual_revision) return;
            const bool active = visible && scene->active();
            if (active && was_active && virtual_published_revision == revision) return;

            // Attach the inspection callback before running providers so GTK can retry a failed refresh.
            if (!virtual_layer) {
                virtual_layer = static_cast<KovaGtkVirtualLayer*>(
                    g_object_new(kova_gtk_virtual_layer_get_type(), nullptr));
                virtual_layer->host = this;
                virtual_layer->inspect = +[](void* host) noexcept {
                    static_cast<Impl*>(host)->native_refresh_virtual(true);
                };
                gtk_overlay_add_overlay(GTK_OVERLAY(native_overlay_widget), GTK_WIDGET(virtual_layer));
                gtk_overlay_set_measure_overlay(GTK_OVERLAY(native_overlay_widget), GTK_WIDGET(virtual_layer), false);
            }
            auto* layer = GTK_WIDGET(virtual_layer);
            gtk_widget_set_visible(layer, visible);
            if (!active) {
                for (const auto& [key, widget] : virtual_widgets) gtk_fixed_remove(GTK_FIXED(layer), widget);
                virtual_widgets.clear();
                virtual_published_revision = 0;
                return;
            }

            // Keep the last published widgets intact until every provider succeeds.
            std::vector<std::pair<NodeId, std::vector<ui::ProjectedAccessNode>>> projections;
            for (const auto surface : scene->surfaces()) {
                if (!nodes.contains(surface)) continue;
                auto fragments = scene->project(surface);
                if (revision != virtual_revision || !scene->active()) return;
                if (!fragments.empty()) projections.emplace_back(surface, std::move(fragments));
            }

            std::set<std::pair<NodeId, std::string>> seen;
            GtkWidget* previous = nullptr;
            for (const auto& [surface, fragments] : projections) {
                for (const auto& fragment : fragments) {
                    const auto& descriptor = fragment.descriptor;
                    if (descriptor.role == Role::None) continue;
                    const auto role = native_role(descriptor.role);
                    const auto key = std::pair{surface, descriptor.stable_key};
                    seen.insert(key);
                    auto& widget = virtual_widgets[key];
                    if (widget && gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(widget)) != role) {
                        gtk_fixed_remove(GTK_FIXED(layer), widget);
                        widget = nullptr;
                    }
                    const auto [x, y, w, h] = fragment.bounds;
                    if (!widget) {
                        widget = GTK_WIDGET(g_object_new(kova_gtk_virtual_element_get_type(),
                                                         "accessible-role", role, nullptr));
                        gtk_fixed_put(GTK_FIXED(layer), widget, x, y);
                    } else {
                        gtk_fixed_move(GTK_FIXED(layer), widget, x, y);
                    }
                    gtk_widget_set_size_request(widget, pixel_extent(w), pixel_extent(h));
                    if (gtk_widget_get_prev_sibling(widget) != previous) {
                        gtk_widget_insert_after(widget, layer, previous);
                    }
                    previous = widget;
                    auto* accessible = GTK_ACCESSIBLE(widget);
                    gtk_accessible_update_property(accessible,
                        GTK_ACCESSIBLE_PROPERTY_LABEL, descriptor.label.c_str(),
                        GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, descriptor.value.c_str(),
                        GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, descriptor.value.c_str(),
                        GTK_ACCESSIBLE_PROPERTY_ROLE_DESCRIPTION, descriptor.metadata.role_description.c_str(), -1);
                    if (descriptor.metadata.heading_level) {
                        gtk_accessible_update_property(accessible, GTK_ACCESSIBLE_PROPERTY_LEVEL,
                                                       int(*descriptor.metadata.heading_level), -1);
                    } else {
                        gtk_accessible_reset_property(accessible, GTK_ACCESSIBLE_PROPERTY_LEVEL);
                    }
                }
            }
            for (auto it = virtual_widgets.begin(); it != virtual_widgets.end();) {
                if (seen.contains(it->first)) {
                    ++it;
                    continue;
                }
                if (it->second) gtk_fixed_remove(GTK_FIXED(layer), it->second);
                it = virtual_widgets.erase(it);
            }
            virtual_published_revision = revision;
        } catch (...) {
            virtual_published_revision = 0;
        }
    }

    static int pixel_extent(float value) {
        if (!std::isfinite(value)) return 0;
        const auto rounded = std::lround(std::max(0.0f, value));
        return static_cast<int>(std::min<long>(rounded, INT_MAX));
    }

    static void draw_canvas(GtkDrawingArea*, cairo_t*, int, int, gpointer) {}

    size_t native_present_gpu_frames() {
        size_t count = 0;
        for (const auto& [id, mount] : gpu_mounts) count += mount->present(require(id).node.bounds);
        return count;
    }

    static gboolean frame_tick(GtkWidget*, GdkFrameClock* clock, gpointer data) {
        auto& self = *static_cast<Impl*>(data);
        self.native_present_gpu_frames();
        const int64_t now = gdk_frame_clock_get_frame_time(clock);
        if (self.last_tick_microseconds == 0) {
            self.last_tick_microseconds = now;
            return G_SOURCE_CONTINUE;
        }
        const int64_t elapsed = std::max<int64_t>(0, now - self.last_tick_microseconds);
        self.last_tick_microseconds = now;
        self.advance_clock(elapsed * 1000);
        return G_SOURCE_CONTINUE;
    }

    void native_mark_created(NodeId id) {
        structural_dirty = true;
        mark_native_dirty(require(id),
            kNativeTextDirty | kNativeBoundsDirty | kNativePaintDirty | kNativeCompositeDirty);
    }

    void native_create_node(NodeId id) {
        if (native_nodes.contains(id)) return;
        const auto& node = require(id).node;
        NativeNode native;
        switch (node.primitive) {
        case PrimitiveKind::View:
            native.widget = gtk_fixed_new();
            native.surface = native.widget;
            break;
        case PrimitiveKind::Text:
            native.widget = GTK_WIDGET(g_object_new(kova_gtk_text_get_type(), nullptr));
            break;
        case PrimitiveKind::Image:
            native.widget = gtk_picture_new();
            break;
        case PrimitiveKind::Scroll:
        case PrimitiveKind::VirtualList:
            native.widget = gtk_scrolled_window_new();
            gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(native.widget),
                                           GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
            native.surface = gtk_fixed_new();
            gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(native.widget), native.surface);
            break;
        case PrimitiveKind::Input:
            native.widget = gtk_entry_new();
            break;
        case PrimitiveKind::Canvas:
            native.widget = gtk_drawing_area_new();
            gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(native.widget), draw_canvas, nullptr, nullptr);
            break;
        case PrimitiveKind::Overlay:
            native.widget = gtk_overlay_new();
            native.surface = gtk_fixed_new();
            gtk_overlay_set_child(GTK_OVERLAY(native.widget), native.surface);
            break;
        }
        if (!native.widget) throw std::runtime_error("failed to create GTK4 widget");
        native.mount = static_cast<KovaGtkMount*>(g_object_new(kova_gtk_mount_get_type(), nullptr));
        g_object_ref_sink(native.mount);
        native.mount->repaint_boundary = node.repaint_boundary;
        if (const auto& gpu = require(id).gpu; gpu && gpu->texture) {
            g_set_object(&native.mount->gpu_texture, gpu->texture.get());
        }
        gtk_widget_set_parent(native.widget, GTK_WIDGET(native.mount));
        g_object_set(G_OBJECT(native.widget), "accessible-role",
                     static_cast<int>(native_role(node.role)), nullptr);
        gtk_accessible_update_property(GTK_ACCESSIBLE(native.widget),
            GTK_ACCESSIBLE_PROPERTY_LABEL, node.name.empty() ? nullptr : node.name.c_str(), -1);
        if (node.accessibility.heading_level) {
            gtk_accessible_update_property(GTK_ACCESSIBLE(native.widget),
                GTK_ACCESSIBLE_PROPERTY_LEVEL, int(*node.accessibility.heading_level), -1);
        }
        if (!node.accessibility.role_description.empty()) {
            gtk_accessible_update_property(GTK_ACCESSIBLE(native.widget),
                GTK_ACCESSIBLE_PROPERTY_ROLE_DESCRIPTION, node.accessibility.role_description.c_str(), -1);
        }
        native.host = this;
        native.id = id;
        g_object_set_data(G_OBJECT(native.widget), kRichInputNodeId, GUINT_TO_POINTER(id));
        auto& mounted = native_nodes.emplace(id, std::move(native)).first->second;
        if (node.primitive == PrimitiveKind::Input) native_connect_editor(mounted);
        if (GTK_IS_SCROLLED_WINDOW(mounted.widget)) native_connect_scroll(mounted);
        native_apply_css(id);
        if (auto client = require(id).text_input) native_bind_text_input(id, std::move(client));
    }

    void native_bind_text_input(NodeId id, std::shared_ptr<const ui::TextInputClient> client) {
        const auto found = native_nodes.find(id);
        if (found == native_nodes.end()) return;
        if (auto previous = std::exchange(found->second.text_input, nullptr)) previous->disconnect(true);
        if (!client) return;
        const auto live = native_nodes.find(id);
        if (live == native_nodes.end() || require(id).text_input != client || live->second.text_input) return;
        auto input = std::make_shared<GtkSurfaceInput>(live->second.widget, native_root_widget, std::move(client));
        live->second.text_input = input;
        input->attach();
    }

    void native_destroy_node(NodeId id) {
        const auto found = native_nodes.find(id);
        if (found == native_nodes.end()) return;
        auto& native = found->second;
        if (auto input = std::exchange(native.text_input, nullptr)) input->disconnect(false);
        hatches.revoke(native.hatch);
        gpu_mounts.erase(id);
        if (native.focus_controller) {
            g_signal_handlers_disconnect_by_data(native.focus_controller, &native);
            g_signal_handlers_disconnect_by_data(
                gtk_editable_get_delegate(GTK_EDITABLE(native.widget)), &native);
            auto& state = require(id);
            state.native_focus = state.native_marked = false;
        }
        if (GTK_IS_SCROLLED_WINDOW(native.widget)) {
            for (auto& binding : native.scroll) {
                g_signal_handler_disconnect(native.widget, binding.notify_handler);
                native_disconnect_adjustment(binding);
            }
        }
        native_remove_style_provider(native.widget, native.paint_provider);
        native_remove_style_provider(native.widget, native.font_provider);
        GtkWidget* mount = GTK_WIDGET(native.mount);
        if (auto* parent = gtk_widget_get_parent(mount)) {
            gtk_fixed_remove(GTK_FIXED(parent), mount);
        }
        g_object_unref(mount);
        native_nodes.erase(found);
    }

    void native_clear_nodes() {
        std::vector<NodeId> ids;
        ids.reserve(native_nodes.size());
        for (const auto& [id, native] : native_nodes) {
            (void)native;
            ids.push_back(id);
        }
        for (const NodeId id : ids) native_destroy_node(id);
    }

    void native_apply_css(NodeId id) {
        const auto found = native_nodes.find(id);
        if (found == native_nodes.end() || !found->second.widget) return;
        const auto& desired = require(id).node.gtk_css_class;
        auto& applied = found->second.applied_css;
        if (desired == applied) return;
        if (!applied.empty()) gtk_widget_remove_css_class(found->second.widget, applied.c_str());
        if (!desired.empty()) gtk_widget_add_css_class(found->second.widget, desired.c_str());
        applied = desired;
    }

    void native_apply_text_layout(NodeId id) {
        auto& native = native_nodes.at(id);
        auto& text = *reinterpret_cast<KovaGtkText*>(native.widget);
        const auto& node = require(id).node;
        const auto width = std::max(0.0f, node.bounds.w - 2 * node.border_width);
        const auto* old = text.layout;
        if (!old || old->font_token != node.font_token || old->font_size != node.font_size) {
            std::ostringstream css;
            css.imbue(std::locale::classic());
            css << '.' << native_style_class(native) << " {font-family:"
                << text_font_family(node.font_token) << ";font-size:" << node.font_size
                << "px;font-weight:" << (text_font_semibold(node.font_token) ? 600 : 400) << ";}";
            // The model provides the base font. GTK application and user CSS
            // can override its properties through the normal cascade.
            native_install_style_provider(native.widget, native.font_provider, css.str(),
                                          GTK_STYLE_PROVIDER_PRIORITY_THEME + 1);
        } else if (old->source == node.text && old->width == width &&
                   old->tabular_nums == node.tabular_nums &&
                   old->spans == node.text_spans) {
            return;
        }
        auto next = std::make_unique<NativeTextLayout>(
            NativeTextLayout{node.text, node.font_token, node.font_size, width, node.tabular_nums, node.text_spans});
        delete std::exchange(text.layout, next.release());
        text.context_serial = 0;
        gtk_widget_queue_draw(native.widget);
    }

    void native_apply_gpu(NodeId id) {
        const auto found = native_nodes.find(id);
        if (found == native_nodes.end()) return;
        const auto& gpu = require(id).gpu;
        auto* mount = found->second.mount;
        auto* texture = gpu ? gpu->texture.get() : nullptr;
        g_set_object(&mount->gpu_texture, texture);
        gtk_widget_queue_draw(GTK_WIDGET(mount));
    }

    static void native_set_repaint_layer(KovaGtkMount& mount, bool enabled) {
        if (mount.repaint_boundary == enabled) return;
        mount.repaint_boundary = enabled;
        if (!enabled) g_clear_pointer(&mount.render_node, gsk_render_node_unref);
        gtk_widget_queue_draw(GTK_WIDGET(&mount));
    }

    static void native_remove_style_provider(GtkWidget* widget, GtkCssProvider*& provider) {
        if (!provider) return;
        gtk_style_context_remove_provider_for_display(
            gtk_widget_get_display(widget), GTK_STYLE_PROVIDER(provider));
        g_clear_object(&provider);
    }

    static const std::string& native_style_class(NativeNode& native) {
        if (native.style_class.empty()) {
            native.style_class = "kova-paint-" +
                std::to_string(reinterpret_cast<std::uintptr_t>(native.widget));
            gtk_widget_add_css_class(native.widget, native.style_class.c_str());
        }
        return native.style_class;
    }

    static void native_install_style_provider(GtkWidget* widget, GtkCssProvider*& provider,
                                              const std::string& rules, guint priority) {
        auto* next = gtk_css_provider_new();
#if GTK_CHECK_VERSION(4, 12, 0)
        gtk_css_provider_load_from_string(next, rules.c_str());
#else
        gtk_css_provider_load_from_data(next, rules.c_str(), rules.size());
#endif
        native_remove_style_provider(widget, provider);
        provider = next;
        gtk_style_context_add_provider_for_display(
            gtk_widget_get_display(widget), GTK_STYLE_PROVIDER(provider), priority);
    }

    void native_apply_paint(NativeNode& native, const HostNode& node) {
        const auto& paint = node.paint;
        if (paint.bg == 0 && paint.color == 0 && node.border_width == 0 &&
            paint.radius == 0 && paint.shadow == 0) {
            native_remove_style_provider(native.widget, native.paint_provider);
            return;
        }
        std::ostringstream css;
        css.imbue(std::locale::classic());
        css << '.' << native_style_class(native) << " {";
        if (paint.bg != 0) {
            css << "background-image:none;background-color:";
            write_css_rgba(css, paint.bg);
            css << ';';
        }
        if (paint.color != 0) {
            css << "color:";
            write_css_rgba(css, paint.color);
            css << ';';
        }
        if (node.border_width > 0) {
            css << "border:" << node.border_width << "px solid ";
            write_css_rgba(css, paint.border_color);
            css << ';';
        }
        if (paint.bg != 0 || node.border_width > 0 || paint.radius > 0) {
            css << "border-radius:" << paint.radius << "px;";
        }
        // ShadowToken uses the same offsets, radii, and opacity as AppKit.
        constexpr std::string_view shadows[] = {
            "", "0 1px 2px rgba(0,0,0,0.16)", "0 3px 5px rgba(0,0,0,0.22)",
            "0 6px 10px rgba(0,0,0,0.28)",
        };
        if (paint.shadow > 0 && paint.shadow < std::size(shadows)) {
            css << "box-shadow:" << shadows[paint.shadow] << ';';
        }
        css << '}';
        native_install_style_provider(native.widget, native.paint_provider, css.str(),
                                      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    }

    void native_apply_presented_composite(NodeId id, const Composite& composite) {
        GtkWidget* widget = GTK_WIDGET(native_nodes.at(id).mount);
        gtk_widget_set_opacity(widget, std::clamp(static_cast<double>(composite.opacity), 0.0, 1.0));
        if (require(id).node.role == Role::TabPanel) gtk_widget_set_visible(widget, composite.opacity > 0);

        auto* parent = GTK_FIXED(gtk_widget_get_parent(widget));
        const auto& bounds = require(id).node.bounds;
        // GtkFixed stores layout placement and the child transform in the same
        // slot. Compose both around the child's local origin.
        const float x = bounds.x + composite.tx;
        const float y = bounds.y + composite.ty;
        if (composite.a == 1 && composite.b == 0 && composite.c == 0 && composite.d == 1) {
            if (x == 0 && y == 0) gtk_fixed_set_child_transform(parent, widget, nullptr);
            else gtk_fixed_move(parent, widget, x, y);
            return;
        }

        graphene_matrix_t matrix;
        graphene_matrix_init_from_2d(&matrix, composite.a, composite.b, composite.c,
                                     composite.d, x, y);
        GskTransform* transform = gsk_transform_matrix(nullptr, &matrix);
        gtk_fixed_set_child_transform(parent, widget, transform);
        gsk_transform_unref(transform);
    }

    void native_sync_node(NodeState& state, uint8_t dirty) {
        const NodeId id = state.node.id;
        const auto found = native_nodes.find(id);
        if (found == native_nodes.end()) return;
        auto& native = found->second;
        GtkWidget* widget = native.widget;

        if (dirty & kNativeTextDirty) {
            if (state.node.primitive == PrimitiveKind::Text && state.node.name.empty()) {
                gtk_accessible_update_property(GTK_ACCESSIBLE(widget), GTK_ACCESSIBLE_PROPERTY_LABEL,
                    state.node.text.empty() ? nullptr : state.node.text.c_str(), -1);
            } else if (state.node.primitive == PrimitiveKind::Input) {
                auto* editable = GTK_EDITABLE(widget);
                if (state.node.text != gtk_editable_get_text(editable)) {
                    gtk_editable_set_text(editable, state.node.text.c_str());
                }
            }
        }
        if (dirty & kNativeBoundsDirty) {
            const auto& bounds = state.node.bounds;
            const int width = pixel_extent(bounds.w);
            const int height = pixel_extent(bounds.h);
            gtk_widget_set_size_request(GTK_WIDGET(native.mount), width, height);
            if (const auto gpu = gpu_mounts.find(id); gpu != gpu_mounts.end()) {
                gtk_widget_set_size_request(gpu->second->widget, width, height);
            }
        }
        if (dirty & kNativePaintDirty) native_apply_paint(native, state.node);

        if (state.node.primitive == PrimitiveKind::Text &&
            (dirty & (kNativeTextDirty | kNativeBoundsDirty))) {
            native_apply_text_layout(id);
        }
        if ((dirty & (kNativeCompositeDirty | kNativeBoundsDirty)) == 0) return;
        const auto presented = state.presented_composite();
        native_apply_presented_composite(id, presented);
        if (state.node.primitive == PrimitiveKind::Scroll ||
            state.node.primitive == PrimitiveKind::VirtualList) {
            native_apply_scroll(native, 0);
            native_apply_scroll(native, 1);
        }
    }

    void native_sync_composites() {
        if (!native_initialized) return;
        for (const auto& [id, native] : native_nodes) {
            (void)native;
            native_apply_presented_composite(id, require(id).presented_composite());
        }
        native_refresh_text_input();
    }

    void native_refresh_text_input() const {
        const auto found = std::ranges::find_if(native_nodes, [](const auto& entry) {
            return entry.second.text_input && entry.second.text_input->focused();
        });
        if (found == native_nodes.end()) return;
        const auto input = found->second.text_input;
        input->update_geometry();
    }

    void native_sync_structure() {
        std::unordered_map<GtkWidget*, GtkWidget*> previous_siblings;
        const auto sync = [&](const auto& self, NodeId id, GtkWidget* surface) -> void {
            native_create_node(id);
            const auto& native = native_nodes.at(id);
            auto*& previous = previous_siblings[surface];
            GtkWidget* widget = GTK_WIDGET(native.mount);
            if (!gtk_widget_get_parent(widget)) {
                const auto& bounds = require(id).node.bounds;
                gtk_fixed_put(GTK_FIXED(surface), widget, bounds.x, bounds.y);
            }
            if (gtk_widget_get_prev_sibling(widget) != previous) {
                gtk_widget_insert_after(widget, surface, previous);
            }
            previous = widget;
            GtkWidget* child_surface = native.surface ? native.surface : surface;
            if (const auto gpu = gpu_mounts.find(id); native.surface && gpu != gpu_mounts.end()) {
                previous_siblings[child_surface] = gpu->second->widget;
            }
            const auto& children = require(id).node.children;
            const auto paint_order = [&](NodeId child) { return require(child).paint_order; };
            if (std::ranges::any_of(children, paint_order)) {
                auto ordered = children;
                std::ranges::stable_sort(ordered, {}, paint_order);
                for (const NodeId child : ordered) self(self, child, child_surface);
            } else {
                for (const NodeId child : children) self(self, child, child_surface);
            }
        };
        if (root_id != ui::kNoNode) sync(sync, root_id, native_root_widget);
    }

    void native_clear_dirty() {
        for (const NodeId id : native_dirty_nodes) {
            if (const auto found = nodes.find(id); found != nodes.end()) found->second.native_dirty = 0;
        }
        native_dirty_nodes.clear();
        structural_dirty = false;
    }

    void native_sync_batch() {
        if (!native_initialized) return;
        if (std::exchange(structural_dirty, false)) native_sync_structure();

        for (const NodeId id : native_dirty_nodes) {
            const auto found = nodes.find(id);
            if (found == nodes.end() || found->second.native_dirty == 0) continue;
            const uint8_t dirty = std::exchange(found->second.native_dirty, 0);
            native_sync_node(found->second, dirty);
        }
        native_dirty_nodes.clear();
        native_present_gpu_frames();
        native_refresh_virtual(false);
        native_refresh_text_input();
    }

    bool native_initialize(std::string* error) {
        if (native_initialized) return true;
        if (!gtk_init_check() || !gdk_display_get_default()) {
            if (error) *error = "gtk_init_check failed; no GTK display is available";
            return false;
        }
        native_window_widget = gtk_window_new();
        g_object_ref_sink(native_window_widget);
        gtk_window_set_title(GTK_WINDOW(native_window_widget), "Kova");
        gtk_window_set_default_size(
            GTK_WINDOW(native_window_widget), pixel_extent(view_size.w), pixel_extent(view_size.h));
        native_box_widget = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        native_overlay_widget = gtk_overlay_new();
        native_root_widget = gtk_fixed_new();
        gtk_overlay_set_child(GTK_OVERLAY(native_overlay_widget), native_root_widget);
        gtk_box_append(GTK_BOX(native_box_widget), native_overlay_widget);
        gtk_window_set_child(GTK_WINDOW(native_window_widget), native_box_widget);
        native_initialized = true;
        for (auto& [id, state] : nodes) {
            if (state.gpu && state.gpu->frame.dmabuf) select_gpu_backing(*state.gpu);
            native_mark_created(id);
        }
        native_sync_batch();
        if (confirmation_resolution) native_show_confirmation();
        native_tick_id = gtk_widget_add_tick_callback(
            native_root_widget, frame_tick, this, nullptr);
        if (error) error->clear();
        return true;
    }

    void native_shutdown(bool retain_bindings = false) {
        finish_confirmation(ui::AgentDecision::Cancel);
        NodeId focused = ui::kNoNode;
        std::shared_ptr<const ui::TextInputClient> client;
        if (retain_bindings) {
            for (const auto& [id, native] : native_nodes) {
                if (native.text_input && native.text_input->focused()) {
                    focused = id;
                    client = require(id).text_input;
                    break;
                }
            }
        }
        if (native_root_widget && native_tick_id != 0) {
            gtk_widget_remove_tick_callback(native_root_widget, native_tick_id);
        }
        native_tick_id = 0;
        last_tick_microseconds = 0;
        hatches.clear();
        root_hatch = {};
        native_clear_nodes();
        if (flush_text_id) g_source_remove(std::exchange(flush_text_id, 0));
        native_clear_dirty();
        native_initialized = false;
        native_root_widget = nullptr;
        if (virtual_layer) {
            virtual_layer->inspect = nullptr;
            virtual_layer->host = nullptr;
            virtual_layer = nullptr;
        }
        virtual_widgets.clear();
        ++virtual_revision;
        native_overlay_widget = nullptr;
        native_box_widget = nullptr;
        if (auto* window = std::exchange(native_window_widget, nullptr)) {
            detail::cancel_native_file_choosers(window);
            gtk_window_destroy(GTK_WINDOW(window));
            g_object_unref(window);
        }
        const auto still_bound = [&] {
            const auto found = nodes.find(focused);
            return found != nodes.end() && found->second.text_input == client;
        };
        try {
            if (client && still_bound() && client->composing() && still_bound()) {
                client->set_marked_text(std::nullopt, u"", {});
            }
        } catch (...) {
            // Text callbacks must not unwind through native teardown.
        }
    }
#endif

    void finish_confirmation(ui::AgentDecision decision) {
        auto resolution = std::exchange(confirmation_resolution, {});
        confirmation_prompt.clear();
#if defined(KOVA_HAVE_GTK4)
        if (auto* banner = std::exchange(native_confirmation, nullptr)) {
            gtk_overlay_remove_overlay(GTK_OVERLAY(native_overlay_widget), banner);
        }
#endif
        if (resolution) resolution(decision);
    }
};

Gtk4NativeHost::Gtk4NativeHost(Viewport viewport) : impl_(std::make_unique<Impl>(viewport)) {}
Gtk4NativeHost::~Gtk4NativeHost() = default;
Gtk4NativeHost::Gtk4NativeHost(Gtk4NativeHost&&) noexcept = default;
Gtk4NativeHost& Gtk4NativeHost::operator=(Gtk4NativeHost&&) noexcept = default;

void Gtk4NativeHost::apply_mount_batch(const MountBatch& batch) {
    if (batch.bytes().empty()) return;
    impl_->apply_batch(batch);
#if defined(KOVA_HAVE_GTK4)
    if (auto* root = native_root()) {
        if (auto* controller = g_object_get_data(G_OBJECT(root), kRichInputKey)) {
            // A cursor notification can replace the binding during refresh.
            const auto retained_controller = own_object(G_OBJECT(g_object_ref(controller)));
            auto* input = static_cast<GtkRichInput*>(g_object_get_data(retained_controller.get(), kRichInputKey));
            input->refresh_cursor();
        }
    }
#endif
}

void Gtk4NativeHost::set_linux_props(NodeId id, const LinuxProps& props) {
    auto& state = impl_->require(id);
    std::string next;
    if (!props.gtk_css_class.empty()) {
        auto sanitized = sanitize_gtk_css_class(props.gtk_css_class);
        if (!sanitized) throw std::invalid_argument("invalid GTK4 CSS class");
        next = std::move(*sanitized);
    }
    if (next != state.node.gtk_css_class) {
        state.node.gtk_css_class = std::move(next);
        ++impl_->stats.css_updates;
#if defined(KOVA_HAVE_GTK4)
        impl_->native_apply_css(id);
#endif
    }
    if (state.node.tabular_nums == props.tabular_nums) return;
    state.node.tabular_nums = props.tabular_nums;
    impl_->update_text_shape(state);
    ++state.node.paint_revision;
    impl_->invalidate_effective_layer(id);
#if defined(KOVA_HAVE_GTK4)
    if (impl_->native_initialized && state.node.primitive == PrimitiveKind::Text) {
        impl_->native_apply_text_layout(id);
    }
#endif
}

const std::string& Gtk4NativeHost::gtk_css_class(NodeId id) const {
    return impl_->require(id).node.gtk_css_class;
}

void Gtk4NativeHost::resize(Viewport viewport) {
    if (!valid_viewport(viewport)) throw std::invalid_argument("invalid GTK4 host viewport");
    impl_->view_size = viewport;
#if defined(KOVA_HAVE_GTK4)
    if (impl_->native_initialized && impl_->native_window_widget) {
        gtk_window_set_default_size(GTK_WINDOW(impl_->native_window_widget),
                                    Impl::pixel_extent(viewport.w),
                                    Impl::pixel_extent(viewport.h));
    }
#endif
}

Viewport Gtk4NativeHost::viewport() const noexcept { return impl_->view_size; }
NodeId Gtk4NativeHost::root() const noexcept { return impl_->root_id; }
bool Gtk4NativeHost::contains(NodeId id) const noexcept { return impl_->nodes.contains(id); }
size_t Gtk4NativeHost::node_count() const noexcept { return impl_->nodes.size(); }

const HostNode& Gtk4NativeHost::node(NodeId id) const { return impl_->require(id).node; }

std::optional<HostNode> Gtk4NativeHost::find_node(NodeId id) const {
    const auto found = impl_->nodes.find(id);
    if (found == impl_->nodes.end()) return std::nullopt;
    return found->second.node;
}

std::vector<NodeId> Gtk4NativeHost::children(NodeId id) const {
    return impl_->require(id).node.children;
}

std::vector<NodeId> Gtk4NativeHost::preorder() const {
    std::vector<NodeId> result;
    const auto visit = [&](const auto& self, NodeId id) -> void {
        result.push_back(id);
        for (const NodeId child : impl_->require(id).node.children) self(self, child);
    };
    if (impl_->root_id != ui::kNoNode) visit(visit, impl_->root_id);
    return result;
}

const HostStats& Gtk4NativeHost::stats() const noexcept { return impl_->stats; }

AccessibilityNode Gtk4NativeHost::accessibility_tree() const {
    if (impl_->accessibility_scene) impl_->accessibility_scene->set_active(true);
#if defined(KOVA_HAVE_GTK4)
    impl_->native_refresh_virtual(false);
#endif
    if (impl_->root_id == ui::kNoNode) return {};
    return impl_->accessibility(impl_->root_id);
}

std::string Gtk4NativeHost::accessibility_tree_json() const {
    const auto tree = accessibility_tree();
    if (tree.id == ui::kNoNode) return "null";
    std::ostringstream out;
    out.imbue(std::locale::classic());
    const auto write = [&](const auto& self, const AccessibilityNode& node) -> void {
        out << "{\"node_id\":" << node.id << ",\"role\":";
        json_string(out, accessible_role_name(node.role));
        out << ",\"name\":";
        json_string(out, node.name);
        ui::write_accessibility_metadata(out, node.metadata);
        out << ",\"children\":[";
        for (size_t i = 0; i < node.children.size(); ++i) {
            if (i != 0) out << ',';
            self(self, node.children[i]);
        }
        bool comma = !node.children.empty();
        for (const auto& fragment : node.fragments) {
            if (comma) out << ',';
            comma = true;
            ui::write_virtual_accessibility(out, fragment);
        }
        out << "]}";
    };
    write(write, tree);
    return out.str();
}

std::shared_ptr<const Gtk4PreparedText> Gtk4NativeHost::prepare_text(
    std::string_view text, uint32_t font_token, float font_size, float width, bool tabular_nums) const {
    if (!std::isfinite(font_size) || font_size <= 0 || !std::isfinite(width) || width < 0) {
        throw std::invalid_argument("invalid GTK4 text measurement");
    }
    return impl_->prepare_text(text, font_token, font_size, width, tabular_nums);
}

TextMeasurement Gtk4NativeHost::measure_text(std::string_view text, uint32_t font_token,
                                             float font_size, float width, bool tabular_nums) const {
    return prepare_text(text, font_token, font_size, width, tabular_nums)->measurement;
}

bool Gtk4NativeHost::present_confirmation(std::string prompt,
                                          std::function<void(ui::AgentDecision)> resolution) {
    if (!resolution || impl_->confirmation_resolution) return false;
    impl_->confirmation_prompt = std::move(prompt);
    impl_->confirmation_resolution = std::move(resolution);
#if defined(KOVA_HAVE_GTK4)
    if (impl_->native_initialized) impl_->native_show_confirmation();
#endif
    return true;
}

void Gtk4NativeHost::resolve_confirmation(ui::AgentDecision decision) {
    impl_->finish_confirmation(decision);
}

bool Gtk4NativeHost::confirmation_visible() const noexcept {
    return static_cast<bool>(impl_->confirmation_resolution);
}

std::string_view Gtk4NativeHost::confirmation_prompt() const noexcept {
    return impl_->confirmation_prompt;
}

TextMeasurement Gtk4NativeHost::text_measurement(NodeId id) const {
    return impl_->require(id).node.text_measurement;
}

void Gtk4NativeHost::set_human_editing(NodeId id, bool focused, bool composing) {
    if (impl_->require(id).node.primitive != PrimitiveKind::Input) {
        throw std::invalid_argument("GTK4 editing state requires an Input node");
    }
    if (focused) impl_->explicit_focus = id;
    else if (impl_->explicit_focus == id) impl_->explicit_focus.reset();
    if (composing) impl_->explicit_marked = id;
    else if (impl_->explicit_marked == id) impl_->explicit_marked.reset();
    flush_deferred_text();
}

bool Gtk4NativeHost::has_marked_text() const noexcept {
#if defined(KOVA_HAVE_GTK4)
    for (const auto& [id, node] : impl_->native_nodes) {
        const auto input = node.text_input;
        if (input && input->composing()) return true;
    }
#endif
    return impl_->explicit_marked.has_value() ||
           std::ranges::any_of(impl_->nodes, [](const auto& pair) { return pair.second.native_marked; });
}

std::optional<NodeId> Gtk4NativeHost::focused_editing_node() const noexcept {
#if defined(KOVA_HAVE_GTK4)
    for (const auto& [id, node] : impl_->native_nodes) {
        if (node.text_input && node.text_input->focused()) return id;
    }
#endif
    for (const auto& [id, state] : impl_->nodes) {
        if (state.native_focus) return id;
    }
    return impl_->explicit_focus;
}

void Gtk4NativeHost::end_human_editing() {
    impl_->explicit_focus.reset();
    impl_->explicit_marked.reset();
    flush_deferred_text();
}

void Gtk4NativeHost::flush_deferred_text() { impl_->flush_deferred_text(); }

size_t Gtk4NativeHost::deferred_text_updates() const noexcept { return impl_->deferred_text.size(); }

bool bind_input(Gtk4NativeHost& host, std::weak_ptr<ui::SimWindow> scene) {
#ifdef KOVA_HAVE_GTK4
    auto* root = host.native_root();
    if (!root) return false;
    const auto root_ref = own_object(GTK_WIDGET(g_object_ref(root)));
    const auto next = scene.lock();
    std::shared_ptr<ui::SimWindow> previous;
    graphene_point_t point{};
    auto* previous_controller = static_cast<GtkEventController*>(g_object_get_data(G_OBJECT(root), kRichInputKey));
    const auto retained_controller = own_object(
        previous_controller ? GTK_EVENT_CONTROLLER(g_object_ref(previous_controller)) : nullptr);
    GtkRichInput* previous_input = nullptr;
    if (previous_controller) {
        previous_input = static_cast<GtkRichInput*>(g_object_get_data(G_OBJECT(previous_controller), kRichInputKey));
        previous = previous_input->scene.lock();
        if (previous && previous == next) return true;
        point = previous_input->point;
        previous_input->scene.reset();
    }
    GtkEventController* controller = nullptr;
    if (next) {
        controller = gtk_event_controller_legacy_new();
        gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_CAPTURE);
        auto* input = new GtkRichInput{root, std::move(scene)};
        g_signal_connect_data(controller, "event",
            G_CALLBACK(+[](GtkEventController*, GdkEvent* event, gpointer data) -> gboolean {
                try { return static_cast<GtkRichInput*>(data)->event(event); }
                catch (...) { return FALSE; }
            }), input, +[](gpointer data, GClosure*) { delete static_cast<GtkRichInput*>(data); },
            G_CONNECT_DEFAULT);
        g_object_set_data(G_OBJECT(controller), kRichInputKey, input);
    }
    // A cursor notification can rebind again. Publish the new binding before
    // restoring the old cursor, and retain the old controller through the call.
    g_object_set_data(G_OBJECT(root), kRichInputKey, controller);
    if (controller) gtk_widget_add_controller(root, controller);
    if (previous_controller) {
        gtk_widget_remove_controller(root, previous_controller);
        previous_input->reset_cursor();
    }
    if (previous && previous->has_pointer_capture()) {
        try { previous->pointer_event({ui::PointerKind::Cancel, point.x, point.y}); }
        catch (...) {}
    }
    return true;
#else
    (void)host;
    (void)scene;
    return false;
#endif
}

ui::Transfer host_transfer(Gtk4NativeHost& host, void* clipboard) {
#ifdef KOVA_HAVE_GTK4
    auto* root = host.native_root();
    auto* native = clipboard ? GDK_CLIPBOARD(clipboard) : root ? gtk_widget_get_clipboard(root) : nullptr;
    if (!native) return {};
    const auto board = std::shared_ptr<GdkClipboard>(GDK_CLIPBOARD(g_object_ref(native)), g_object_unref);
    return {
        .write_clipboard = [board](const ui::TransferData& data) {
            auto* provider = transfer_provider(data);
            if (!provider) return false;
            const bool result = gdk_clipboard_set_content(board.get(), provider);
            g_object_unref(provider);
            return result;
        },
        .read_clipboard = [board](ui::TransferRead complete) {
            start_transfer_read(G_OBJECT(board.get()), transfer_mimes(gdk_clipboard_get_formats(board.get())),
                                std::move(complete));
        },
    };
#else
    (void)host;
    (void)clipboard;
    return {};
#endif
}

bool bind_drop_target(Gtk4NativeHost& host, std::weak_ptr<ui::SimWindow> scene) {
#ifdef KOVA_HAVE_GTK4
    auto* root = host.native_root();
    if (!root) return false;
    auto* controller = static_cast<GtkEventController*>(g_object_get_data(G_OBJECT(root), kDropTargetKey));
    if (controller) {
        g_object_set_data(G_OBJECT(root), kDropTargetKey, nullptr);
        gtk_widget_remove_controller(root, controller);
    }
    if (scene.expired()) return true;
    auto* target = gtk_drop_target_async_new(nullptr, GDK_ACTION_COPY);
    auto* binding = new GtkDropBindingRef(std::make_shared<GtkDropBinding>(GtkDropBinding{std::move(scene)}));
    g_object_set_data_full(G_OBJECT(target), kDropTargetKey, binding,
                           +[](gpointer data) { delete static_cast<GtkDropBindingRef*>(data); });
    g_signal_connect(target, "accept", G_CALLBACK(+[](GtkDropTargetAsync*, GdkDrop* drop, gpointer data) -> gboolean {
        const auto live = *static_cast<GtkDropBindingRef*>(data);
        try { return !live->scene.expired() && !transfer_mimes(gdk_drop_get_formats(drop)).empty(); }
        catch (...) { return FALSE; }
    }), binding);
    g_signal_connect(target, "drag-enter", G_CALLBACK(hover_drop), binding);
    g_signal_connect(target, "drag-motion", G_CALLBACK(hover_drop), binding);
    g_signal_connect(target, "drag-leave", G_CALLBACK(+[](GtkDropTargetAsync*, GdkDrop*, gpointer data) {
        const auto live = *static_cast<GtkDropBindingRef*>(data);
        try {
            if (const auto scene = live->scene.lock())
                scene->drop_event({live->x, live->y, ui::DropPhase::Leave, {}});
        } catch (...) {}
    }), binding);
    g_signal_connect(target, "drop", G_CALLBACK((+[](GtkDropTargetAsync*, GdkDrop* drop,
                                                  double x, double y, gpointer data) -> gboolean {
        const auto live = *static_cast<GtkDropBindingRef*>(data);
        if (live->scene.expired() || !(gdk_drop_get_actions(drop) & GDK_ACTION_COPY)) return FALSE;
        try {
            auto formats = transfer_mimes(gdk_drop_get_formats(drop));
            if (formats.empty()) return FALSE;
            auto complete = [weak = std::weak_ptr<GtkDropBinding>(live), drop, x, y](auto items) {
                bool accepted = false;
                try {
                    if (const auto active = weak.lock()) {
                        if (const auto scene = active->scene.lock(); scene && items && !items->empty())
                            accepted = scene->drop_event({float(x), float(y), ui::DropPhase::Drop, std::move(*items)});
                    }
                } catch (...) {}
                gdk_drop_finish(drop, accepted ? GDK_ACTION_COPY : static_cast<GdkDragAction>(0));
            };
            start_transfer_read(G_OBJECT(drop), std::move(formats), std::move(complete));
            return TRUE;
        } catch (...) { return FALSE; }
    })), binding);
    gtk_widget_add_controller(root, GTK_EVENT_CONTROLLER(target));
    g_object_set_data(G_OBJECT(root), kDropTargetKey, target);
    return true;
#else
    (void)host;
    (void)scene;
    return false;
#endif
}

bool set_drag_data(Gtk4NativeHost& host, const ui::TransferData& data) {
#ifdef KOVA_HAVE_GTK4
    auto* root = host.native_root();
    if (!root) return false;
    auto* provider = data.empty() ? nullptr : transfer_provider(data);
    if (!data.empty() && !provider) return false;
    auto* source = static_cast<GtkDragSource*>(g_object_get_data(G_OBJECT(root), kDragSourceKey));
    if (!source && !provider) return true;
    if (!source) {
        source = gtk_drag_source_new();
        gtk_drag_source_set_actions(source, GDK_ACTION_COPY);
        g_signal_connect(source, "drag-begin", G_CALLBACK((+[](GtkDragSource* drag,
                                                              GdkDrag*, gpointer data) {
            // GdkDrag retains the provider for the active session.
            gtk_drag_source_set_content(drag, nullptr);
            auto* root = GTK_WIDGET(data);
            auto* controller = g_object_get_data(G_OBJECT(root), kRichInputKey);
            if (!controller) return;
            auto* input = static_cast<GtkRichInput*>(g_object_get_data(G_OBJECT(controller), kRichInputKey));
            const auto scene = input->scene.lock();
            try {
                if (scene && scene->has_pointer_capture())
                    scene->pointer_event({ui::PointerKind::Cancel, input->point.x, input->point.y});
            } catch (...) {}
        })), root);
        gtk_widget_add_controller(root, GTK_EVENT_CONTROLLER(source));
        g_object_set_data(G_OBJECT(root), kDragSourceKey, source);
    }
    gtk_drag_source_set_content(source, provider);
    if (provider) g_object_unref(provider);
    return true;
#else
    (void)host;
    (void)data;
    return false;
#endif
}

bool Gtk4NativeHost::bind_text_input(NodeId id, std::shared_ptr<const ui::TextInputClient> client) {
    const auto found = impl_->nodes.find(id);
    if (found == impl_->nodes.end() || (client && !client->complete())) return false;
    auto& state = found->second;
    if (state.node.primitive != PrimitiveKind::Canvas && state.node.primitive != PrimitiveKind::View) return false;
    if (state.text_input == client) return true;
    state.text_input = client;
#if defined(KOVA_HAVE_GTK4)
    impl_->native_bind_text_input(id, std::move(client));
#endif
    return true;
}

bool Gtk4NativeHost::focus_text_input(NodeId id) {
#if defined(KOVA_HAVE_GTK4)
    const auto found = impl_->native_nodes.find(id);
    return found != impl_->native_nodes.end() && found->second.text_input &&
           gtk_widget_grab_focus(found->second.widget);
#else
    (void)id;
    return false;
#endif
}

bool Gtk4NativeHost::text_input_composing(NodeId id) const {
#if defined(KOVA_HAVE_GTK4)
    const auto found = impl_->native_nodes.find(id);
    if (found != impl_->native_nodes.end()) {
        const auto input = found->second.text_input;
        return input && input->composing();
    }
#else
    (void)id;
#endif
    return false;
}

Gtk4GpuSurface Gtk4NativeHost::submit_gpu_frame(NodeId id, Gtk4GpuFrame frame) {
    auto& node = impl_->require(id);
    if (node.node.primitive != PrimitiveKind::Canvas) {
        throw std::invalid_argument("GTK4 GPU frames require a Canvas node");
    }
    validate_gpu_frame(frame);
    Gtk4GpuSurface state{
        .frame = impl_->next_gpu_frame++, .width = frame.width, .height = frame.height,
        .requested_dmabuf = frame.dmabuf.has_value(),
    };
    Impl::GpuAttachment attachment{std::move(frame), state};
    impl_->select_gpu_backing(attachment);
    node.gpu = std::move(attachment);
    ++node.node.paint_revision;
    impl_->invalidate_effective_layer(id);
#if defined(KOVA_HAVE_GTK4)
    impl_->native_apply_gpu(id);
#endif
    return node.gpu->state;
}

void Gtk4NativeHost::detach_gpu_surface(NodeId id) {
    auto& node = impl_->require(id);
    if (!node.gpu) return;
    node.gpu.reset();
    ++node.node.paint_revision;
    impl_->invalidate_effective_layer(id);
#if defined(KOVA_HAVE_GTK4)
    impl_->native_apply_gpu(id);
#endif
}

std::optional<Gtk4GpuSurface> Gtk4NativeHost::gpu_surface(NodeId id) const {
    const auto& gpu = impl_->require(id).gpu;
    return gpu ? std::optional(gpu->state) : std::nullopt;
}

void Gtk4NativeHost::set_portal_backend(std::shared_ptr<Gtk4PortalBackend> backend) {
    impl_->portal_backend = std::move(backend);
}

void Gtk4NativeHost::choose_file(Gtk4FileDialogRequest request, Gtk4FileDialogCompletion completion) {
    if (!completion) throw std::invalid_argument("GTK4 file chooser requires a completion");
    auto backend = impl_->portal_backend;
    if (!backend) {
        completion({});
        return;
    }
    _GtkWidget* parent = nullptr;
#if defined(KOVA_HAVE_GTK4)
    parent = native_window();
#endif
    backend->choose_file(std::move(request), parent, std::move(completion));
}

Gtk4PortalSettings Gtk4NativeHost::read_portal_settings(std::string_view name_space) const {
    const auto backend = impl_->portal_backend;
    return backend ? backend->read_settings(name_space) : Gtk4PortalSettings{};
}

void Gtk4NativeHost::advance_frame_clock(std::chrono::nanoseconds elapsed) {
    impl_->advance_clock(elapsed.count());
}

void Gtk4NativeHost::step_frame_clock() {
    impl_->step_all_springs();
#if defined(KOVA_HAVE_GTK4)
    impl_->native_sync_composites();
#endif
}

Composite Gtk4NativeHost::presented_composite(NodeId id) const {
    return impl_->require(id).presented_composite();
}

bool Gtk4NativeHost::springs_animating() const noexcept {
    for (const auto& [id, state] : impl_->nodes) {
        (void)id;
        for (const auto& spring : state.springs) {
            if (spring.moving()) return true;
        }
    }
    return false;
}

std::optional<GskLayer> Gtk4NativeHost::gsk_layer(NodeId boundary) const {
    const auto found = impl_->layers.find(boundary);
    if (found == impl_->layers.end()) return std::nullopt;
    auto result = found->second;
    result.nodes = 0;
    for (const auto& [id, state] : impl_->nodes) {
        (void)id;
        if (state.node.repaint_layer == boundary) ++result.nodes;
    }
    return result;
}

std::vector<GskLayer> Gtk4NativeHost::gsk_layers() const {
    std::vector<GskLayer> result;
    result.reserve(impl_->layers.size());
    for (const auto& [boundary, layer] : impl_->layers) {
        (void)boundary;
        auto snapshot = layer;
        snapshot.nodes = 0;
        for (const auto& [id, state] : impl_->nodes) {
            (void)id;
            if (state.node.repaint_layer == layer.boundary) ++snapshot.nodes;
        }
        result.push_back(snapshot);
    }
    return result;
}

uint64_t Gtk4NativeHost::gsk_render_node_id(NodeId boundary) const {
    const auto found = impl_->layers.find(boundary);
    return found == impl_->layers.end() ? 0 : found->second.render_node_id;
}

void Gtk4NativeHost::reset() noexcept {
    impl_->finish_confirmation(ui::AgentDecision::Cancel);
#if defined(KOVA_HAVE_GTK4)
    impl_->native_shutdown();
#endif
    impl_->nodes.clear();
    impl_->shape_dirty.clear();
    impl_->deferred_text.clear();
    impl_->explicit_focus.reset();
    impl_->explicit_marked.reset();
    impl_->layers.clear();
    impl_->root_id = ui::kNoNode;
    impl_->stats = {};
    impl_->next_gsk_render_id = 1;
    impl_->next_gpu_frame = 1;
    impl_->pending_frame_ns = 0;
}

#if defined(KOVA_HAVE_GTK4)
void Gtk4NativeHost::set_native_scroll_handler(
    std::function<void(NodeId, ui::ScrollAxis, float)> handler) {
    impl_->native_scroll_handler = std::move(handler);
}

bool Gtk4NativeHost::initialize_native(std::string* error) {
    return impl_->native_initialize(error);
}

void Gtk4NativeHost::shutdown_native() noexcept {
    impl_->native_shutdown(true);
    if (!impl_->deferred_text.empty()) impl_->flush_deferred_text();
}

void Gtk4NativeHost::present_native() {
    if (!impl_->native_initialized || !impl_->native_window_widget) {
        throw std::logic_error("GTK4 native host is not initialized");
    }
    gtk_window_present(GTK_WINDOW(impl_->native_window_widget));
}

bool Gtk4NativeHost::native_ready() const noexcept { return impl_->native_initialized; }

_GtkWidget* Gtk4NativeHost::native_window() const noexcept {
    return impl_->native_window_widget;
}

_GtkWidget* Gtk4NativeHost::native_root() const noexcept {
    return impl_->native_root_widget;
}

_GtkWidget* Gtk4NativeHost::native_widget(NodeId id) const noexcept {
    const auto found = impl_->native_nodes.find(id);
    return found == impl_->native_nodes.end() ? nullptr : found->second.widget;
}

_GtkIMContext* Gtk4NativeHost::native_input_context(NodeId id) const noexcept {
    const auto found = impl_->native_nodes.find(id);
    return found != impl_->native_nodes.end() && found->second.text_input
        ? found->second.text_input->context() : nullptr;
}

_GtkWidget* gtk4_view(ui::HatchView<ui::Gtk4View> view) noexcept {
    return reinterpret_cast<_GtkWidget*>(view.raw());
}

ui::Hatch<ui::Gtk4View> Gtk4NativeHost::hatch(NodeId id) {
    if (!impl_->native_initialized) return {};
    if (id == ui::kNoNode) {
        auto& key = impl_->root_hatch;
        if (!key.key()) key = impl_->hatches.publish<ui::Gtk4View>(
            reinterpret_cast<uintptr_t>(impl_->native_root_widget));
        return key;
    }
    const auto native = impl_->native_nodes.find(id);
    if (native == impl_->native_nodes.end()) return {};
    auto& key = native->second.hatch;
    if (!key.key()) key = impl_->hatches.publish<ui::Gtk4View>(
        reinterpret_cast<uintptr_t>(native->second.widget));
    return key;
}

void Gtk4NativeHost::set_gpu_view(NodeId id, std::shared_ptr<ui::GpuViewHost> view,
                                  Gtk4GpuPresentation presentation) {
    const auto& native = impl_->native_nodes.at(id);
    const auto& node = impl_->require(id).node;
    const auto previous = impl_->gpu_mounts.find(id);
    if (previous != impl_->gpu_mounts.end() && previous->second->host == view) return;
    if (view && !native.surface && node.primitive != PrimitiveKind::Canvas) {
        throw std::invalid_argument("GPU view requires a GTK4 child container or Canvas");
    }
    if (view && std::ranges::any_of(impl_->gpu_mounts, [&](const auto& entry) {
        return entry.second->host == view;
    })) throw std::invalid_argument("GpuViewHost is already mounted");
    impl_->gpu_mounts.erase(id);
    if (view) {
        GtkWidget* parent = native.surface ? native.surface : GTK_WIDGET(native.mount);
        auto mount = std::make_unique<GtkGpuMount>(std::move(view), parent, presentation);
        const auto bounds = node.bounds;
        gtk_widget_set_size_request(mount->widget, Impl::pixel_extent(bounds.w), Impl::pixel_extent(bounds.h));
        mount->present(bounds);
        impl_->gpu_mounts.emplace(id, std::move(mount));
    }
}

size_t Gtk4NativeHost::present_gpu_frames() { return impl_->native_present_gpu_frames(); }

_GskRenderNode* Gtk4NativeHost::native_render_node(NodeId boundary) const noexcept {
    const auto found = impl_->native_nodes.find(boundary);
    return found == impl_->native_nodes.end() ? nullptr : found->second.mount->render_node;
}

_GdkTexture* Gtk4NativeHost::native_gpu_texture(NodeId id) const noexcept {
    const auto node = impl_->nodes.find(id);
    return node != impl_->nodes.end() && node->second.gpu ? node->second.gpu->texture.get() : nullptr;
}

unsigned Gtk4NativeHost::native_accessible_role(NodeId id) const noexcept {
    const auto found = impl_->nodes.find(id);
    return found == impl_->nodes.end()
        ? static_cast<unsigned>(GTK_ACCESSIBLE_ROLE_NONE)
        : static_cast<unsigned>(Impl::native_role(found->second.node.role));
}

TextMeasurement Gtk4NativeHost::native_text_measurement(NodeId id) const {
    if (impl_->require(id).node.primitive == PrimitiveKind::Text) {
        auto* text = reinterpret_cast<KovaGtkText*>(native_widget(id));
        if (text && text->layout) return pango_text_measurement(kova_gtk_text_prepare(*text));
    }
    return text_measurement(id);
}

_GskRenderNode* gtk4_text_render_node(const Gtk4PreparedText& text, uint32_t rgba) {
    const auto c = ui::rgba8_from_rrggbbaa(rgba);
    return text_render_node(text, {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f});
}
#endif

} // namespace kova::ui_host
