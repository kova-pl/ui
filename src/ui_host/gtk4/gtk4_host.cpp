#include "kova/ui_host/gtk4_host.hpp"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <climits>
#include <cmath>
#include <list>
#include <locale>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>
#if defined(KOVA_HAVE_GTK4)
#include <gtk/gtk.h>
#include <pango/pangocairo.h>
#endif
namespace kova::ui_host {
#if defined(KOVA_HAVE_GTK4)
namespace detail { void cancel_native_file_choosers(GtkWidget* parent); }
#endif
namespace { std::atomic<uint32_t> g_gtk4_native_windows{0}; constexpr size_t kMaxCssClassBytes = 64; constexpr float kFrameSeconds = 1.0f / 120.0f; constexpr int64_t kFrameNanoseconds = 8'333'333; constexpr float kSpringStiffness = 190.0f; constexpr float kSpringDamping = 28.0f; bool ascii_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
bool ascii_ident_start(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; } bool ascii_ident_cont(char c) { return ascii_ident_start(c) || (c >= '0' && c <= '9') || c == '-'; } void validate_gpu_frame(const Gtk4GpuFrame& f) { if (!f.width || !f.height || f.width > INT_MAX || f.height > INT_MAX || (!f.dmabuf && !f.memory))
{ throw std::invalid_argument("invalid GTK4 GPU frame dimensions or backing"); } if (const auto& d = f.dmabuf) { if (!d->owner || !d->fourcc || d->planes.empty() || d->planes.size() > 4 || std::ranges::any_of(d->planes, [](const auto& p) { return p.fd < 0 || p.stride == 0; })) throw std::invalid_argument("invalid GTK4 DMA-BUF planes or owner"); } if (const auto& m = f.memory) {
if (!m->owner || uint64_t(f.width) * 4 > m->stride || m->rgba.size() / f.height < m->stride) throw std::invalid_argument("invalid GTK4 GPU pixel span, stride or owner"); } } TextMeasurement deterministic_measure(std::string_view text, float size, float wrap_w) { if (text.empty()) { return {}; } const float lh = std::ceil(size * 1.25f); float max_w = 0.0f, cur_w = 0.0f; uint32_t lines = 1;
for (size_t i = 0; i < text.size();) { const uint8_t b = static_cast<uint8_t>(text[i]); if (b == '\n') { max_w = std::max(max_w, cur_w); cur_w = 0.0f; ++lines; ++i; continue; } const size_t step = (b < 0x80) ? 1 : (b < 0xe0) ? 2 : (b < 0xf0) ? 3 : 4; const float adv = (step >= 3) ? size : size * 0.6f; if (wrap_w > 0.0f && cur_w > 0.0f && cur_w + adv > wrap_w) { max_w = std::max(max_w, cur_w); cur_w = 0.0f; ++lines; }
cur_w += adv; i += std::min(step, text.size() - i); } max_w = std::max(max_w, cur_w); return {max_w, lines * lh, lines}; }
#if defined(KOVA_HAVE_GTK4)
template <class T> auto own_object(T* o) { return std::unique_ptr<T, decltype(&g_object_unref)>(o, g_object_unref); } void release_gpu_owner(gpointer d) { delete static_cast<std::shared_ptr<const void>*>(d); } template <typename T> void release_surface(gpointer d) { delete static_cast<std::shared_ptr<const T>*>(d); } GdkTexture* memory_texture(const Gtk4GpuFrame& f, const Gtk4MemoryFrame& m) {
auto* b = g_bytes_new_with_free_func(m.rgba.data(), m.rgba.size(), release_gpu_owner, new std::shared_ptr<const void>(m.owner)); auto* t = gdk_memory_texture_new(f.width, f.height, m.premultiplied ? GDK_MEMORY_R8G8B8A8_PREMULTIPLIED : GDK_MEMORY_R8G8B8A8, b, m.stride); g_bytes_unref(b); return t; }
#if GTK_CHECK_VERSION(4, 14, 0)
GdkTexture* dmabuf_texture(GdkDisplay* disp, const Gtk4GpuFrame& f, const Gtk4DmabufFrame& d) { auto* fmts = gdk_display_get_dmabuf_formats(disp); if (!fmts || !gdk_dmabuf_formats_contains(fmts, d.fourcc, d.modifier)) return nullptr; const auto b = own_object(gdk_dmabuf_texture_builder_new()); gdk_dmabuf_texture_builder_set_display(b.get(), disp);
gdk_dmabuf_texture_builder_set_width(b.get(), f.width); gdk_dmabuf_texture_builder_set_height(b.get(), f.height); gdk_dmabuf_texture_builder_set_fourcc(b.get(), d.fourcc); gdk_dmabuf_texture_builder_set_modifier(b.get(), d.modifier); gdk_dmabuf_texture_builder_set_premultiplied(b.get(), d.premultiplied); gdk_dmabuf_texture_builder_set_n_planes(b.get(), d.planes.size()); for (size_t i = 0; i < d.planes.size(); ++i) {
gdk_dmabuf_texture_builder_set_fd(b.get(), i, d.planes[i].fd); gdk_dmabuf_texture_builder_set_stride(b.get(), i, d.planes[i].stride); gdk_dmabuf_texture_builder_set_offset(b.get(), i, d.planes[i].offset); } auto owner = std::make_unique<std::shared_ptr<const void>>(d.owner); auto* tex = gdk_dmabuf_texture_builder_build(b.get(), release_gpu_owner, owner.get(), nullptr); if (tex) owner.release(); return tex; }
#endif
PangoFontMap* text_font_map() { thread_local auto m = own_object(pango_cairo_font_map_new()); return m.get(); } int pango_units(float px) { return int(std::clamp(std::round(double(px) * PANGO_SCALE), 1.0, double(INT_MAX))); } const char* text_font_family(uint32_t tok) { return tok == 4 ? "monospace" : "Sans"; } bool text_font_semibold(uint32_t tok) { return tok == 2 || tok == 3; }
void configure_text_layout(PangoLayout* lay, std::string_view txt, int wrap_w, bool tab, std::span<const ui::TextSpanRun> spans = {}) { if (txt.size() > INT_MAX) throw std::length_error("GTK4 text exceeds Pango length limit"); pango_layout_set_text(lay, txt.empty() ? "" : txt.data(), int(txt.size())); pango_layout_set_width(lay, wrap_w); pango_layout_set_wrap(lay, PANGO_WRAP_WORD_CHAR); if (tab || !spans.empty()) {
auto* attrs = pango_attr_list_new(); if (tab) pango_attr_list_insert(attrs, pango_attr_font_features_new("tnum=1")); const auto p16 = [](uint32_t v) -> guint16 { v &= 0xffu; return guint16((v << 8) | v); }; for (const auto& r : spans) { const guint s = guint(std::min<size_t>(r.byte_begin, txt.size())), e = guint(std::min<size_t>(r.byte_end, txt.size())); if (e <= s) continue;
const auto add = [&](PangoAttribute* a) { a->start_index = s; a->end_index = e; pango_attr_list_insert(attrs, a); }; if (r.color) { add(pango_attr_foreground_new(p16(r.color >> 24), p16(r.color >> 16), p16(r.color >> 8))); if ((r.color & 0xffu) < 0xffu) add(pango_attr_foreground_alpha_new(p16(r.color))); }
if (r.bg) { add(pango_attr_background_new(p16(r.bg >> 24), p16(r.bg >> 16), p16(r.bg >> 8))); if ((r.bg & 0xffu) < 0xffu) add(pango_attr_background_alpha_new(p16(r.bg))); } if (r.flags & 1u) add(pango_attr_underline_new(PANGO_UNDERLINE_SINGLE)); } pango_layout_set_attributes(lay, attrs); pango_attr_list_unref(attrs);
} } TextMeasurement pango_text_measurement(PangoLayout* lay) { if (pango_layout_get_character_count(lay) == 0) { return {}; } int mw = 0, mh = 0; pango_layout_get_size(lay, &mw, &mh); return {mw / float(PANGO_SCALE), mh / float(PANGO_SCALE), uint32_t(pango_layout_get_line_count(lay))}; } Gtk4PreparedText pango_prepare(std::string_view txt, uint32_t tok, float sz, float w, bool tab) {
if (txt.empty()) { return {}; } const auto ctx = own_object(pango_font_map_create_context(text_font_map())); const auto lay = own_object(pango_layout_new(ctx.get())); auto* f = pango_font_description_new(); pango_font_description_set_family(f, text_font_family(tok)); pango_font_description_set_absolute_size(f, pango_units(sz));
if (text_font_semibold(tok)) pango_font_description_set_weight(f, PANGO_WEIGHT_SEMIBOLD); pango_layout_set_font_description(lay.get(), f); pango_font_description_free(f); configure_text_layout(lay.get(), txt, w > 0 ? pango_units(w) : -1, tab); Gtk4PreparedText prep{.measurement = pango_text_measurement(lay.get())}; std::map<PangoFont*, std::string> fonts;
std::unique_ptr<PangoLayoutIter, decltype(&pango_layout_iter_free)> it(pango_layout_get_iter(lay.get()), pango_layout_iter_free); do { const auto* run = pango_layout_iter_get_run_readonly(it.get()); if (!run || !run->item->analysis.font) continue; auto [ent, ins] = fonts.try_emplace(run->item->analysis.font); if (ins) { auto* id = pango_font_serialize(ent->first); gsize nb = 0;
ent->second.assign(static_cast<const char*>(g_bytes_get_data(id, &nb)), nb); g_bytes_unref(id); } PangoRectangle log{}; pango_layout_iter_get_run_extents(it.get(), nullptr, &log); auto& gr = prep.runs.emplace_back(Gtk4PreparedText::Run{ent->second, log.x / float(PANGO_SCALE), pango_layout_iter_get_run_baseline(it.get()) / float(PANGO_SCALE), {}});
gr.glyphs.reserve(run->glyphs->num_glyphs); for (int i = 0; i < run->glyphs->num_glyphs; ++i) { const auto& g = run->glyphs->glyphs[i]; gr.glyphs.push_back({g.glyph, g.geometry.width, g.geometry.x_offset, g.geometry.y_offset, bool(g.attr.is_cluster_start), bool(g.attr.is_color)});
} } while (pango_layout_iter_next_run(it.get())); return prep; } GskRenderNode* text_render_node(const Gtk4PreparedText& txt, const GdkRGBA& col) { const auto ctx = own_object(pango_font_map_create_context(text_font_map())); auto* snap = gtk_snapshot_new(); std::map<std::string_view, decltype(own_object(static_cast<PangoFont*>(nullptr)))> fonts; for (const auto& run : txt.runs) {
auto f = fonts.find(run.font); if (f == fonts.end()) { auto* id = g_bytes_new_static(run.font.data(), run.font.size()); f = fonts.emplace(run.font, own_object(pango_font_deserialize(ctx.get(), id, nullptr))).first; g_bytes_unref(id); } if (!f->second) { continue; } auto* gs = pango_glyph_string_new(); pango_glyph_string_set_size(gs, int(run.glyphs.size())); for (int i = 0; i < gs->num_glyphs; ++i) {
const auto& g = run.glyphs[i]; gs->glyphs[i] = {g.index, {g.advance, g.x_offset, g.y_offset}, {g.cluster_start, g.color}}; gs->log_clusters[i] = 0; } const graphene_point_t pt{run.x, run.baseline}; if (auto* n = gsk_text_node_new(f->second.get(), gs, &col, &pt)) { gtk_snapshot_append_node(snap, n); gsk_render_node_unref(n); }
pango_glyph_string_free(gs); } return gtk_snapshot_free_to_node(snap); } struct NativeTextLayout { std::string source; uint32_t font_token; float font_size, width; bool tabular_nums; std::vector<ui::TextSpanRun> spans; }; struct KovaGtkText { GtkWidget parent_instance; NativeTextLayout* layout; PangoLayout* shaped; guint context_serial; GskRenderNode* glyph_node; GdkRGBA color;
}; struct KovaGtkTextClass { GtkWidgetClass parent_class; }; G_DEFINE_TYPE(KovaGtkText, kova_gtk_text, GTK_TYPE_WIDGET) PangoLayout* kova_gtk_text_prepare(KovaGtkText& t) { auto* w = GTK_WIDGET(&t); auto* ctx = gtk_widget_get_pango_context(w); const auto ser = pango_context_get_serial(ctx); const auto& d = *t.layout;
const bool mapped = gtk_widget_get_mapped(w); const float lw = mapped ? float(gtk_widget_get_width(w)) : d.width; const int ww = (mapped || lw > 0) ? pango_units(lw) : -1; if (!t.shaped || pango_layout_get_context(t.shaped) != ctx || t.context_serial != ser) { g_clear_object(&t.shaped); t.shaped = pango_layout_new(ctx); configure_text_layout(t.shaped, d.source, ww, d.tabular_nums, d.spans); t.context_serial = ser;
g_clear_pointer(&t.glyph_node, gsk_render_node_unref); } else if (pango_layout_get_width(t.shaped) != ww) { pango_layout_set_width(t.shaped, ww); g_clear_pointer(&t.glyph_node, gsk_render_node_unref); } return t.shaped; } void kova_gtk_text_snapshot(GtkWidget* w, GtkSnapshot* snap) {
auto& t = *reinterpret_cast<KovaGtkText*>(w); if (!t.layout || t.layout->source.empty()) return; auto* lay = kova_gtk_text_prepare(t); GdkRGBA col;
#if GTK_CHECK_VERSION(4, 10, 0)
gtk_widget_get_color(w, &col);
#else
gtk_style_context_get_color(gtk_widget_get_style_context(w), &col);
#endif
if (!t.glyph_node || !gdk_rgba_equal(&col, &t.color)) { g_clear_pointer(&t.glyph_node, gsk_render_node_unref); t.color = col; auto* gs = gtk_snapshot_new(); gtk_snapshot_append_layout(gs, lay, &col); t.glyph_node = gtk_snapshot_free_to_node(gs); }
if (t.glyph_node) gtk_snapshot_append_node(snap, t.glyph_node); } void kova_gtk_text_dispose(GObject* o) { auto& t = *reinterpret_cast<KovaGtkText*>(o); delete std::exchange(t.layout, nullptr); g_clear_object(&t.shaped); g_clear_pointer(&t.glyph_node, gsk_render_node_unref); G_OBJECT_CLASS(kova_gtk_text_parent_class)->dispose(o); } void kova_gtk_text_css_changed(GtkWidget* w, GtkCssStyleChange* c) {
GTK_WIDGET_CLASS(kova_gtk_text_parent_class)->css_changed(w, c); gtk_widget_queue_draw(w); } void kova_gtk_text_class_init(KovaGtkTextClass* k) { G_OBJECT_CLASS(k)->dispose = kova_gtk_text_dispose; auto* wc = GTK_WIDGET_CLASS(k); wc->snapshot = kova_gtk_text_snapshot; wc->css_changed = kova_gtk_text_css_changed;
gtk_widget_class_set_css_name(wc, "label"); gtk_widget_class_set_accessible_role(wc, GTK_ACCESSIBLE_ROLE_LABEL); } void kova_gtk_text_init(KovaGtkText* t) { gtk_widget_set_overflow(GTK_WIDGET(t), GTK_OVERFLOW_HIDDEN); } struct KovaGtkMount { GtkWidget parent_instance; gboolean repaint_boundary; GskRenderNode* render_node; GdkTexture* gpu_texture; };
struct KovaGtkMountClass { GtkWidgetClass parent_class; }; G_DEFINE_TYPE(KovaGtkMount, kova_gtk_mount, GTK_TYPE_WIDGET) void kova_gtk_mount_snapshot(GtkWidget* w, GtkSnapshot* snap) { auto& m = *reinterpret_cast<KovaGtkMount*>(w); auto* dst = m.repaint_boundary ? gtk_snapshot_new() : snap;
for (GtkWidget* ch = gtk_widget_get_first_child(w); ch; ch = gtk_widget_get_next_sibling(ch)) { gtk_widget_snapshot_child(w, ch, dst); } if (m.gpu_texture) { const graphene_rect_t b{{0, 0}, {float(gtk_widget_get_width(w)), float(gtk_widget_get_height(w))}}; gtk_snapshot_append_texture(dst, m.gpu_texture, &b); } if (!m.repaint_boundary) { return; } g_clear_pointer(&m.render_node, gsk_render_node_unref);
m.render_node = gtk_snapshot_free_to_node(dst); if (m.render_node) gtk_snapshot_append_node(snap, m.render_node); } void kova_gtk_mount_dispose(GObject* o) { auto& m = *reinterpret_cast<KovaGtkMount*>(o); g_clear_pointer(&m.render_node, gsk_render_node_unref); g_clear_object(&m.gpu_texture); while (GtkWidget* ch = gtk_widget_get_first_child(GTK_WIDGET(o))) gtk_widget_unparent(ch);
G_OBJECT_CLASS(kova_gtk_mount_parent_class)->dispose(o); } void kova_gtk_mount_class_init(KovaGtkMountClass* k) { G_OBJECT_CLASS(k)->dispose = kova_gtk_mount_dispose; auto* wc = GTK_WIDGET_CLASS(k); wc->snapshot = kova_gtk_mount_snapshot; gtk_widget_class_set_layout_manager_type(wc, GTK_TYPE_BIN_LAYOUT);
gtk_widget_class_set_css_name(wc, "kova-mount"); gtk_widget_class_set_accessible_role(wc, GTK_ACCESSIBLE_ROLE_PRESENTATION); } void kova_gtk_mount_init(KovaGtkMount*) {} GdkTexture* memory_surface_texture(std::shared_ptr<const Gtk4MemorySurface> f, ui::GpuViewport vp) { if (!f || !vp.pixel_width || !vp.pixel_height || vp.pixel_width > INT_MAX || vp.pixel_height > INT_MAX ||
f->stride / 4 < vp.pixel_width || f->bytes.size() / f->stride < vp.pixel_height) return nullptr; auto* hold = new std::shared_ptr<const Gtk4MemorySurface>(f); GBytes* b = g_bytes_new_with_free_func(f->bytes.data(), f->bytes.size(), release_surface<Gtk4MemorySurface>, hold); GdkTexture* t = gdk_memory_texture_new(vp.pixel_width, vp.pixel_height, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED, b, f->stride);
g_bytes_unref(b); return t; } GdkTexture* frame_texture(GtkWidget* w, const ui::GpuFrame& frame) { const auto dma = std::dynamic_pointer_cast<const Gtk4DmaBufSurface>(frame.surface); if (!dma) return memory_surface_texture(std::dynamic_pointer_cast<const Gtk4MemorySurface>(frame.surface), frame.viewport);
#if defined(__linux__) && GTK_CHECK_VERSION(4, 14, 0)
if (dma->storage && dma->fourcc && !dma->planes.empty() && dma->planes.size() <= 4 && std::ranges::all_of(dma->planes, [](const auto& p) { return p.fd >= 0 && p.stride != 0; }) && frame.viewport.pixel_width <= INT_MAX && frame.viewport.pixel_height <= INT_MAX) { auto* hold = new std::shared_ptr<const Gtk4DmaBufSurface>(dma); auto* b = gdk_dmabuf_texture_builder_new();
gdk_dmabuf_texture_builder_set_display(b, gtk_widget_get_display(w)); gdk_dmabuf_texture_builder_set_width(b, frame.viewport.pixel_width); gdk_dmabuf_texture_builder_set_height(b, frame.viewport.pixel_height); gdk_dmabuf_texture_builder_set_fourcc(b, dma->fourcc); gdk_dmabuf_texture_builder_set_modifier(b, dma->modifier); gdk_dmabuf_texture_builder_set_premultiplied(b, dma->premultiplied);
gdk_dmabuf_texture_builder_set_n_planes(b, guint(dma->planes.size())); for (guint i = 0; i < dma->planes.size(); ++i) { gdk_dmabuf_texture_builder_set_fd(b, i, dma->planes[i].fd); gdk_dmabuf_texture_builder_set_stride(b, i, dma->planes[i].stride); gdk_dmabuf_texture_builder_set_offset(b, i, dma->planes[i].offset); }
GdkTexture* tex = gdk_dmabuf_texture_builder_build(b, release_surface<Gtk4DmaBufSurface>, hold, nullptr); g_object_unref(b); if (tex) { return tex; } delete hold; }
#else
(void)w;
#endif
return memory_surface_texture(dma->fallback, frame.viewport); } struct GtkGpuMount { std::shared_ptr<ui::GpuViewHost> host; GtkWidget* widget = nullptr; gulong render_signal = 0; std::shared_ptr<const Gtk4GlSurface> gl_frame; GtkGpuMount(std::shared_ptr<ui::GpuViewHost> r, GtkWidget* parent, Gtk4GpuPresentation pres) : host(std::move(r)) {
if (pres == Gtk4GpuPresentation::GlArea) { widget = gtk_gl_area_new(); gtk_gl_area_set_auto_render(GTK_GL_AREA(widget), FALSE); render_signal = g_signal_connect(widget, "render", G_CALLBACK(render_gl), this); } else { widget = gtk_picture_new(); gtk_picture_set_can_shrink(GTK_PICTURE(widget), TRUE);
#if GTK_CHECK_VERSION(4, 8, 0)
gtk_picture_set_content_fit(GTK_PICTURE(widget), GTK_CONTENT_FIT_FILL);
#else
gtk_picture_set_keep_aspect_ratio(GTK_PICTURE(widget), FALSE);
#endif
} g_object_ref_sink(widget); gtk_widget_set_can_target(widget, FALSE); if (GTK_IS_FIXED(parent)) { gtk_fixed_put(GTK_FIXED(parent), widget, 0, 0); gtk_widget_insert_after(widget, parent, nullptr); } else gtk_widget_set_parent(widget, parent); } ~GtkGpuMount() { if (render_signal) g_signal_handler_disconnect(widget, render_signal);
if (GtkWidget* p = gtk_widget_get_parent(widget)) { if (GTK_IS_FIXED(p)) gtk_fixed_remove(GTK_FIXED(p), widget); else gtk_widget_unparent(widget); } g_object_unref(widget); host->shutdown(); } static gboolean render_gl(GtkGLArea* area, GdkGLContext*, gpointer d) { const auto& s = *static_cast<GtkGpuMount*>(d); return s.gl_frame && s.gl_frame->present(area); }
bool present(Rect b) { float scale = gtk_widget_get_scale_factor(widget);
#if GTK_CHECK_VERSION(4, 12, 0)
if (GtkNative* n = gtk_widget_get_native(widget)) { if (GdkSurface* sf = gtk_native_get_surface(n)) scale = gdk_surface_get_scale(sf); }
#endif
host->resize(ui::GpuViewport::from_logical(b.w, b.h, scale)); auto f = host->take_frame(); if (!f) { return false; } if (render_signal) { const auto gl = std::dynamic_pointer_cast<const Gtk4GlSurface>(f->surface); if (!gl) return false; gl_frame = gl; gtk_gl_area_queue_render(GTK_GL_AREA(widget)); } else { GdkTexture* tex = frame_texture(widget, *f); if (!tex) return false;
gtk_picture_set_paintable(GTK_PICTURE(widget), GDK_PAINTABLE(tex)); g_object_unref(tex); } return true; } }; void write_css_rgba(std::ostream& css, uint32_t bits) { const auto c = host_rgba8(bits); css << "rgba(" << unsigned(c.r) << ',' << unsigned(c.g) << ',' << unsigned(c.b) << ',' << double(c.a) / 255.0 << ')'; }
class GtkSurfaceInput : public std::enable_shared_from_this<GtkSurfaceInput> { public: GtkSurfaceInput(GtkWidget* w, std::shared_ptr<const ui::TextInputClient> c) : widget_(w), client_(std::move(c)), im_(own_object(gtk_im_multicontext_new())) {} void attach() { gtk_widget_set_focusable(widget_, TRUE); gtk_im_context_set_client_widget(im_.get(), widget_); key_ctrl_ = gtk_event_controller_key_new();
gtk_event_controller_key_set_im_context(GTK_EVENT_CONTROLLER_KEY(key_ctrl_), im_.get()); gtk_widget_add_controller(widget_, key_ctrl_); foc_ctrl_ = gtk_event_controller_focus_new(); g_signal_connect(foc_ctrl_, "enter", G_CALLBACK(+[](GtkEventControllerFocus*, gpointer d) { auto& s = *static_cast<GtkSurfaceInput*>(d); s.focused_ = true; gtk_im_context_focus_in(s.im_.get()); s.update_geometry();
}), this); g_signal_connect(foc_ctrl_, "leave", G_CALLBACK(+[](GtkEventControllerFocus*, gpointer d) { auto& s = *static_cast<GtkSurfaceInput*>(d); s.focused_ = false; (void)s.client_->cancel_composition(); gtk_im_context_focus_out(s.im_.get()); }), this); gtk_widget_add_controller(widget_, foc_ctrl_); g_signal_connect(im_.get(), "commit", G_CALLBACK(+[](GtkIMContext*, const char* str, gpointer d) {
auto& s = *static_cast<GtkSurfaceInput*>(d); if (!str) return; glong n = 0; gunichar2* u16 = g_utf8_to_utf16(str, -1, nullptr, &n, nullptr); if (u16) { s.client_->replace_text(std::nullopt, {reinterpret_cast<const char16_t*>(u16), size_t(n)}); g_free(u16); } }), this); g_signal_connect(im_.get(), "preedit-changed", G_CALLBACK(+[](GtkIMContext* ctx, gpointer d) { auto& s = *static_cast<GtkSurfaceInput*>(d);
char* str = nullptr; int cur = 0; gtk_im_context_get_preedit_string(ctx, &str, nullptr, &cur); if (str && *str) { glong n = 0; gunichar2* u16 = g_utf8_to_utf16(str, -1, nullptr, &n, nullptr); if (u16) { const uint32_t c = uint32_t(std::clamp<glong>(cur, 0, n)); s.client_->set_marked_text(std::nullopt, {reinterpret_cast<const char16_t*>(u16), size_t(n)}, {c, c}); g_free(u16); }
} else s.client_->unmark_text(); g_free(str); }), this); } void disconnect(bool cancel) { if (!live_) { return; } live_ = false; if (cancel) { (void)client_->cancel_composition(); } g_signal_handlers_disconnect_by_data(im_.get(), this); if (foc_ctrl_) { g_signal_handlers_disconnect_by_data(foc_ctrl_, this); gtk_widget_remove_controller(widget_, foc_ctrl_); }
if (key_ctrl_) { gtk_widget_remove_controller(widget_, key_ctrl_); } gtk_im_context_set_client_widget(im_.get(), nullptr); } void update_geometry() { if (!live_ || !focused_) { return; } if (const auto cb = client_->caret_bounds()) { const GdkRectangle area{int(std::floor(cb->x)), int(std::floor(cb->y)), std::max(1, int(std::ceil(cb->w))), std::max(1, int(std::ceil(cb->h)))};
gtk_im_context_set_cursor_location(im_.get(), &area); } } [[nodiscard]] GtkIMContext* context() const noexcept { return im_.get(); } [[nodiscard]] bool focused() const noexcept { return live_ && focused_; } [[nodiscard]] bool composing() const { return live_ && client_->composing(); } private:
GtkWidget* widget_ = nullptr; std::shared_ptr<const ui::TextInputClient> client_; std::unique_ptr<GtkIMContext, decltype(&g_object_unref)> im_; GtkEventController* key_ctrl_ = nullptr; GtkEventController* foc_ctrl_ = nullptr; bool focused_ = false, live_ = true; };
#endif
} AccessibleRole accessible_role_for(Role r) noexcept { return ui::valid_role(r) ? r : Role::None; } std::string_view accessible_role_name(AccessibleRole r) noexcept { return ui::role_name(r); } std::string_view atspi_role_name(AccessibleRole r) noexcept { static constexpr std::array<std::string_view, 26> kNames{
"unknown", "grouping", "heading", "label", "push button", "link", "image", "list", "list item", "option", "text", "dialog", "status bar", "menu", "menu item", "page tab list", "page tab", "panel", "tree", "tree item", "table", "table row", "table cell", "column header", "separator", "paragraph"}; const auto idx = static_cast<size_t>(r);
return idx < kNames.size() ? kNames[idx] : "unknown"; } std::string_view primitive_name(PrimitiveKind p) noexcept { static constexpr std::array<std::string_view, 8> kPrims{"View", "Text", "Image", "Scroll", "VirtualList", "Input", "Canvas", "Overlay"}; const auto idx = static_cast<size_t>(p); return idx < kPrims.size() ? kPrims[idx] : "View"; } std::optional<std::string> sanitize_gtk_css_class(std::string_view t) {
while (!t.empty() && ascii_space(t.front())) { t.remove_prefix(1); } while (!t.empty() && ascii_space(t.back())) t.remove_suffix(1); if (t.empty() || t.size() > kMaxCssClassBytes || !ascii_ident_start(t.front())) return std::nullopt; if (!std::all_of(t.begin() + 1, t.end(), ascii_ident_cont)) { return std::nullopt; } return std::string(t); } struct Gtk4NativeHost::Impl {
struct GpuAttachment { Gtk4GpuFrame frame; Gtk4GpuSurface state;
#if defined(KOVA_HAVE_GTK4)
std::shared_ptr<GdkTexture> texture;
#endif
}; struct NodeState { HostNode node; std::array<float, 2> mount_scroll{}; bool has_composite = false, native_focus = false, native_marked = false, shape_dirty = false; uint32_t paint_order = 0; uint8_t native_dirty = 0; std::optional<GpuAttachment> gpu; std::shared_ptr<const ui::TextInputClient> text_input; }; Viewport view_size;
KovaScene* scene = nullptr; std::unordered_map<NodeId, NodeState> nodes; std::map<NodeId, GskLayer> layers; HostStats stats; uint64_t next_gsk_render_id = 1, next_gpu_frame = 1; int64_t pending_frame_ns = 0; mutable std::mutex text_mutex, owner_ctx_mutex; std::thread::id owner_tid{}; std::atomic<uint64_t> desktop_gen{0}, wake_seq{0}; std::atomic<bool> desktop_open{false}, desktop_native{false}; float scale_override = 0.0f;
#if defined(KOVA_HAVE_GTK4)
using TextKey = std::tuple<std::string, uint32_t, float, float, bool>; mutable std::list<TextKey> text_recency; mutable std::map<TextKey, std::pair<std::shared_ptr<const Gtk4PreparedText>, std::list<TextKey>::iterator>> text_cache;
#endif
static constexpr uint8_t kNativeTextDirty = 1u << 0, kNativeBoundsDirty = 1u << 1, kNativePaintDirty = 1u << 2, kNativeCompositeDirty = 1u << 3; std::vector<NodeId> shape_dirty; std::optional<NodeId> explicit_focus, explicit_marked; std::shared_ptr<Gtk4PortalBackend> portal_backend; std::string confirmation_prompt;
std::function<void(ui::AgentDecision)> confirmation_resolution; explicit Impl(Viewport initial) : view_size(initial) { if (!kova_scene_valid_viewport(initial.w, initial.h)) throw std::invalid_argument("invalid GTK4 host viewport"); scene = kova_scene_create(KOVA_SCENE_FLAG_SINGLE_ROOT);
#if defined(KOVA_HAVE_GTK4)
portal_backend = make_gtk4_portal_backend();
#endif
} ~Impl() {
#if defined(KOVA_HAVE_GTK4)
native_shutdown();
#endif
kova_scene_destroy(scene); } NodeState& require(NodeId id) { if (!id) { throw std::out_of_range("GTK4 host node ID is zero"); } const auto it = nodes.find(id); if (it == nodes.end()) { throw std::out_of_range("unknown GTK4 host node"); } return it->second; } const NodeState& require(NodeId id) const { if (!id) { throw std::out_of_range("GTK4 host node ID is zero"); } const auto it = nodes.find(id);
if (it == nodes.end()) { throw std::out_of_range("unknown GTK4 host node"); } return it->second; } void finish_confirmation(ui::AgentDecision d) { auto cb = std::exchange(confirmation_resolution, nullptr); confirmation_prompt.clear();
#if defined(KOVA_HAVE_GTK4)
if (native_confirmation && native_overlay_widget) { gtk_overlay_remove_overlay(GTK_OVERLAY(native_overlay_widget), native_confirmation); native_confirmation = nullptr; }
#endif
if (cb) cb(d); } std::shared_ptr<const Gtk4PreparedText> prepare_text(std::string_view txt, uint32_t tok, float sz, float w, bool tab) const {
#if defined(KOVA_HAVE_GTK4)
TextKey key{std::string(txt), tok, sz, w, tab}; { const std::lock_guard lk(text_mutex); if (auto it = text_cache.find(key); it != text_cache.end()) { text_recency.splice(text_recency.end(), text_recency, it->second.second); return it->second.first; } } auto prep = std::make_shared<const Gtk4PreparedText>(pango_prepare(txt, tok, sz, w, tab));
const std::lock_guard lk(text_mutex); auto [it, ins] = text_cache.try_emplace(key, prep, text_recency.end()); if (ins) { text_recency.push_back(std::move(key)); it->second.second = std::prev(text_recency.end()); if (text_cache.size() > 512) { text_cache.erase(text_recency.front()); text_recency.pop_front(); } } return it->second.first;
#else
(void)tok; (void)tab; return std::make_shared<const Gtk4PreparedText>(Gtk4PreparedText{deterministic_measure(txt, sz, w), {}});
#endif
} void update_text_shape(NodeState& st) { if (st.node.primitive != PrimitiveKind::Text && st.node.primitive != PrimitiveKind::Input) { st.node.text_measurement = {}; return; } const float w = std::max(0.0f, st.node.bounds.w - 2 * st.node.border_width); st.node.text_measurement = prepare_text(st.node.text, st.node.font_token, st.node.font_size, w, st.node.tabular_nums)->measurement; }
void mark_shape_dirty(NodeState& st) { if (!st.shape_dirty) { st.shape_dirty = true; shape_dirty.push_back(st.node.id); } } void select_gpu_backing(GpuAttachment& att) const { const auto& f = att.frame;
#if defined(KOVA_HAVE_GTK4)
#if GTK_CHECK_VERSION(4, 14, 0)
if (native_initialized && f.dmabuf) { if (auto* tex = dmabuf_texture(gtk_widget_get_display(native_window_widget), f, *f.dmabuf)) { att.texture.reset(tex, g_object_unref); att.state.backing = Gtk4GpuBacking::Dmabuf; return; } }
#endif
if (att.state.backing == Gtk4GpuBacking::Memory) return; if (f.memory) att.texture.reset(memory_texture(f, *f.memory), g_object_unref); else att.texture.reset();
#endif
att.state.backing = f.memory ? Gtk4GpuBacking::Memory : Gtk4GpuBacking::Unavailable; } void refresh_layer_ids(NodeId id, NodeId inh) { auto& st = require(id); NodeId eff = inh; if (st.node.repaint_boundary) { auto& ly = layers.at(id); ly.parent_layer = inh; eff = id; } st.node.repaint_layer = eff; st.node.gsk_render_node_id = eff ? layers.at(eff).render_node_id : 0;
for (NodeId ch : st.node.children) refresh_layer_ids(ch, eff); } void assign_layers(NodeId id, NodeId inh) { auto& st = require(id); if (st.node.repaint_boundary) { auto it = layers.find(id); if (it == layers.end()) { ++stats.gsk_nodes_created; it = layers.emplace(id, GskLayer{id, inh, next_gsk_render_id++, 1, 0, 0}).first; } else it->second.parent_layer = inh; inh = id; }
st.node.repaint_layer = inh; st.node.gsk_render_node_id = inh ? layers.at(inh).render_node_id : 0; for (NodeId ch : st.node.children) assign_layers(ch, inh); } void invalidate_layer(NodeId b) { if (!b) { return; } auto& ly = layers.at(b); ++ly.invalidations; ++ly.generation; ly.render_node_id = next_gsk_render_id++; ++stats.gsk_invalidations; ++stats.gsk_nodes_created; refresh_layer_ids(b, ly.parent_layer); }
void sync_node_from_scene(NodeId id, NodeState& st) { KovaSceneNodeSnapshotC snap{}; if (!kova_scene_get_node(scene, id, &snap)) return; st.node.id = id; st.node.parent = snap.parent; st.node.primitive = static_cast<PrimitiveKind>(snap.primitive); st.node.role = static_cast<Role>(snap.role);
st.node.boundary_flags = snap.boundary_flags; st.node.repaint_boundary = snap.repaint_layer != 0; st.node.bounds = snap.bounds; st.node.border_width = snap.border_width; st.paint_order = snap.paint_order; st.node.composite = snap.target_composite; st.node.paint = snap.paint; st.node.font_token = snap.font_token; st.node.font_size = snap.font_size;
st.node.accessibility.heading_level = snap.heading_level ? std::optional<uint8_t>(snap.heading_level) : std::nullopt; uint32_t len = 0; if (const char* p = kova_scene_node_name(scene, id, &len)) st.node.name.assign(p, len); if (const char* p = kova_scene_node_role_desc(scene, id, &len)) st.node.accessibility.role_description.assign(p, len);
if (const char* p = kova_scene_node_text(scene, id, &len)) { st.node.text.assign(p, len); } uint32_t sc = 0; const auto* sp = kova_scene_node_text_spans(scene, id, &sc); st.node.text_spans.assign(sp ? sp : nullptr, sp ? sp + sc : nullptr); st.node.children.resize(snap.child_count);
if (snap.child_count) (void)kova_scene_children(scene, id, st.node.children.data(), snap.child_count); } void sync_editing_to_scene(NodeId id, const NodeState& st) { const bool foc = st.native_focus || explicit_focus == id; const bool comp = st.native_marked || explicit_marked == id;
(void)kova_scene_set_node_editing(scene, id, foc, comp); } void apply_batch(const MountBatch& batch) { const auto raw = batch.bytes(); KovaSceneApplyStatsC sc_stats{}; if (kova_scene_apply_mount_batch(scene, reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), &sc_stats) != KOVA_SCENE_OK)
{ throw std::invalid_argument("invalid GTK4 MountBatch"); } ++stats.batches; stats.ops += sc_stats.op_count; stats.dirty_ops[0] += sc_stats.dirty_composite; stats.dirty_ops[1] += sc_stats.dirty_paint; stats.dirty_ops[2] += sc_stats.dirty_layout; stats.dirty_ops[3] += sc_stats.dirty_tree; stats.creates += sc_stats.creates; stats.removes += sc_stats.removes; stats.moves += sc_stats.moves;
stats.bounds += sc_stats.bounds_ops; stats.texts += sc_stats.text_ops; stats.paints += sc_stats.paint_ops; stats.repaint_layers += sc_stats.repaint_layer_ops; stats.composites += sc_stats.composite_ops; if (sc_stats.retired_count > 0) { std::vector<uint32_t> ret(sc_stats.retired_count);
const uint32_t n = kova_scene_retired_nodes(scene, ret.data(), sc_stats.retired_count); for (uint32_t i = 0; i < n; ++i) { const NodeId rid = ret[i];
#if defined(KOVA_HAVE_GTK4)
if (native_initialized) { structural_dirty = true; native_destroy_node(rid); }
#endif
layers.erase(rid); if (explicit_focus == rid) explicit_focus.reset(); if (explicit_marked == rid) { explicit_marked.reset(); } nodes.erase(rid); } } for (uint32_t i = 0; i < batch.size(); ++i) { const auto op = batch.op(i); if (op.opcode == KOVA_MOUNT_CREATE_NODE && kova_scene_contains(scene, op.node_id)) { sync_node_from_scene(op.node_id, nodes[op.node_id]); } }
for (uint32_t i = 0; i < batch.size(); ++i) { const auto op = batch.op(i); const auto code = static_cast<ui::MountOpcode>(op.opcode); if (code == ui::MountOpcode::RemoveNode) { continue; } auto& st = nodes[op.node_id]; const bool prev_rb = st.node.repaint_boundary; const auto prev_scroll = st.mount_scroll;
if (code == ui::MountOpcode::SetComposite && st.has_composite && !(op.reserved[0] & KOVA_MOUNT_HAS_SCROLL_FLAGS)) { KovaSceneNodeSnapshotC sn{}; if (kova_scene_get_node(scene, op.node_id, &sn)) { const float sx = (op.payload.composite.scroll_x != prev_scroll[0]) ? op.payload.composite.scroll_x : st.node.composite.scroll_x;
const float sy = (op.payload.composite.scroll_y != prev_scroll[1]) ? op.payload.composite.scroll_y : st.node.composite.scroll_y; (void)kova_scene_set_scroll_offset(scene, op.node_id, sx, sy); } } sync_node_from_scene(op.node_id, st); if (st.node.parent && nodes.contains(st.node.parent)) sync_node_from_scene(st.node.parent, nodes.at(st.node.parent)); switch (code) {
case ui::MountOpcode::CreateNode: { const NodeId inh = st.node.parent ? require(st.node.parent).node.repaint_layer : ui::kNoNode; assign_layers(op.node_id, inh); invalidate_layer(inh);
#if defined(KOVA_HAVE_GTK4)
if (native_initialized) { structural_dirty = true; mark_native_dirty(st, 0x0f); }
#endif
break; } case ui::MountOpcode::MoveNode: invalidate_layer(require(op.payload.move.parent).node.repaint_layer);
#if defined(KOVA_HAVE_GTK4)
if (native_initialized) structural_dirty = true;
#endif
break; case ui::MountOpcode::SetBounds: ++st.node.paint_revision; mark_shape_dirty(st); invalidate_layer(st.node.repaint_layer);
#if defined(KOVA_HAVE_GTK4)
if (native_initialized) { structural_dirty = true; mark_native_dirty(st, kNativeBoundsDirty | kNativePaintDirty); }
#endif
break; case ui::MountOpcode::SetText: if (!(st.node.primitive == PrimitiveKind::Input && kova_scene_is_node_editing(scene, op.node_id))) { ++st.node.paint_revision; mark_shape_dirty(st); invalidate_layer(st.node.repaint_layer);
#if defined(KOVA_HAVE_GTK4)
if (native_initialized) mark_native_dirty(st, kNativeTextDirty);
#endif
} break; case ui::MountOpcode::SetPaint: ++st.node.paint_revision; invalidate_layer(st.node.repaint_layer);
#if defined(KOVA_HAVE_GTK4)
if (native_initialized) mark_native_dirty(st, kNativePaintDirty);
#endif
break; case ui::MountOpcode::SetRepaintLayer: { const NodeId inh = st.node.parent ? require(st.node.parent).node.repaint_layer : ui::kNoNode; if (!st.node.repaint_boundary && prev_rb) { layers.erase(op.node_id); } assign_layers(op.node_id, inh); invalidate_layer(inh);
#if defined(KOVA_HAVE_GTK4)
if (auto it = native_nodes.find(op.node_id); it != native_nodes.end()) native_set_repaint_layer(*it->second.mount, st.node.repaint_boundary);
#endif
break; } case ui::MountOpcode::SetComposite: st.mount_scroll = {op.payload.composite.scroll_x, op.payload.composite.scroll_y}; if (!st.has_composite) { st.has_composite = true; (void)kova_scene_configure_node_spring(scene, op.node_id, kSpringStiffness, kSpringDamping, 0.0f); } ++st.node.composite_revision; if (st.node.repaint_layer) ++stats.gsk_reuses;
#if defined(KOVA_HAVE_GTK4)
if (native_initialized) mark_native_dirty(st, kNativeCompositeDirty);
#endif
break; case ui::MountOpcode::SetName:
#if defined(KOVA_HAVE_GTK4)
if (auto it = native_nodes.find(op.node_id); it != native_nodes.end()) gtk_accessible_update_property(GTK_ACCESSIBLE(it->second.widget), GTK_ACCESSIBLE_PROPERTY_LABEL, st.node.name.empty() ? nullptr : st.node.name.c_str(), -1);
#endif
break; case ui::MountOpcode::SetTextSpans:
#if defined(KOVA_HAVE_GTK4)
if (native_initialized) mark_native_dirty(st, kNativeTextDirty);
#endif
break; default: break; } } if (const NodeId r = kova_scene_root(scene)) { refresh_tree_children(r); } finish_batch(); } void refresh_tree_children(NodeId id) { auto it = nodes.find(id); if (it == nodes.end()) return; const uint32_t cnt = kova_scene_children(scene, id, nullptr, 0); it->second.node.children.resize(cnt); if (cnt) (void)kova_scene_children(scene, id, it->second.node.children.data(), cnt);
for (NodeId ch : it->second.node.children) refresh_tree_children(ch); } void finish_batch() { for (NodeId id : shape_dirty) { if (auto it = nodes.find(id); it != nodes.end() && it->second.shape_dirty) { it->second.shape_dirty = false; update_text_shape(it->second); } } shape_dirty.clear();
#if defined(KOVA_HAVE_GTK4)
native_sync_batch();
#endif
} void flush_deferred_text() { if (kova_scene_flush_deferred_text(scene) > 0) { for (auto& [id, st] : nodes) { if (st.node.primitive != PrimitiveKind::Input) { continue; } const std::string old = st.node.text; sync_node_from_scene(id, st); if (st.node.text != old) { ++st.node.paint_revision; mark_shape_dirty(st); invalidate_layer(st.node.repaint_layer);
#if defined(KOVA_HAVE_GTK4)
if (native_initialized) mark_native_dirty(st, kNativeTextDirty);
#endif
} } } finish_batch(); } Composite get_presented(NodeId id) const { (void)require(id); KovaSceneNodeSnapshotC snap{}; (void)kova_scene_get_node(scene, id, &snap); return snap.presented_composite; } void step_all_springs() { (void)kova_scene_step_springs(scene, kFrameSeconds); ++stats.frame_steps; } void advance_clock(int64_t elapsed_ns) {
if (elapsed_ns < 0) { throw std::invalid_argument("negative GTK4 frame interval"); } pending_frame_ns += elapsed_ns; if (pending_frame_ns < kFrameNanoseconds) return; while (pending_frame_ns >= kFrameNanoseconds) { pending_frame_ns -= kFrameNanoseconds; step_all_springs(); }
#if defined(KOVA_HAVE_GTK4)
native_sync_composites();
#endif
} AccessibilityNode accessibility(NodeId id) const { const auto& st = require(id); AccessibilityNode out{id, accessible_role_for(st.node.role), st.node.name, st.node.bounds, {}, st.node.accessibility, {}}; const uint32_t vc = kova_scene_virtual_ax_children(scene, id, nullptr, 0); if (vc > 0) { std::vector<uint32_t> vids(vc); (void)kova_scene_virtual_ax_children(scene, id, vids.data(), vc);
for (uint32_t vid : vids) { KovaVirtualAxItemC vi{}; if (!kova_scene_get_virtual_ax_item(scene, id, vid, &vi)) continue; ui::AccessibilityMetadata md{vi.heading_level ? std::optional<uint8_t>(vi.heading_level) : std::nullopt, {}}; Rect wb{st.node.bounds.x + vi.local_bounds.x, st.node.bounds.y + vi.local_bounds.y, vi.local_bounds.w, vi.local_bounds.h};
out.fragments.push_back({{{vi.stable_key_utf8, vi.stable_key_len}, static_cast<Role>(vi.role), {vi.label_utf8, vi.label_len}, {vi.value_utf8, vi.value_len}, std::move(md), vi.local_bounds}, wb}); } } out.children.reserve(st.node.children.size()); for (NodeId ch : st.node.children) out.children.push_back(accessibility(ch)); return out; }
#if defined(KOVA_HAVE_GTK4)
std::function<void(NodeId, ui::ScrollAxis, float)> native_scroll_handler; struct NativeNode { struct ScrollAxis { NativeNode* node = nullptr; size_t index = 0; GtkAdjustment* adjustment = nullptr; gulong notify_handler = 0, changed_handler = 0, value_handler = 0; bool setting = false; double effective = 0; }; GtkWidget *widget = nullptr, *surface = nullptr;
KovaGtkMount* mount = nullptr; GtkCssProvider *paint_provider = nullptr, *font_provider = nullptr; std::string style_class, applied_css; ui::Hatch<ui::Gtk4View> hatch; Impl* host = nullptr; NodeId id = ui::kNoNode; GtkEventController* focus_controller = nullptr; std::shared_ptr<GtkSurfaceInput> text_input; std::array<ScrollAxis, 2> scroll;
}; GtkWidget *native_window_widget = nullptr, *native_box_widget = nullptr, *native_overlay_widget = nullptr; GtkWidget *native_confirmation = nullptr, *native_root_widget = nullptr; std::unordered_map<NodeId, NativeNode> native_nodes; std::unordered_map<NodeId, std::unique_ptr<GtkGpuMount>> gpu_mounts; ui::HatchRegistry hatches; ui::Hatch<ui::Gtk4View> root_hatch; std::vector<NodeId> native_dirty_nodes;
bool structural_dirty = false, native_initialized = false; guint native_tick_id = 0, flush_text_id = 0; int64_t last_tick_us = 0; GMainContext* owner_ctx = nullptr; using MainContextPtr = std::unique_ptr<GMainContext, decltype(&g_main_context_unref)>; static MainContextPtr own_main_context(GMainContext* c = nullptr) noexcept { return MainContextPtr(c, g_main_context_unref); } MainContextPtr publish_owner_ctx_locked(GMainContext* next) noexcept { return own_main_context(std::exchange(owner_ctx, next ? g_main_context_ref(next) : nullptr)); } MainContextPtr acquire_owner_ctx_locked() const noexcept { return own_main_context(owner_ctx ? g_main_context_ref(owner_ctx) : nullptr); } MainContextPtr detach_owner_ctx_locked() noexcept { return own_main_context(std::exchange(owner_ctx, nullptr)); } void mark_native_dirty(NodeState& st, uint8_t m) { if (!st.native_dirty) native_dirty_nodes.push_back(st.node.id); st.native_dirty |= m; }
static int pixel_extent(float v) { return !std::isfinite(v) ? 0 : int(std::min<long>(std::lround(std::max(0.0f, v)), INT_MAX)); } static void draw_canvas(GtkDrawingArea*, cairo_t*, int, int, gpointer) {} void schedule_text_flush() { if (!kova_scene_deferred_text_count(scene) || flush_text_id) { return; } flush_text_id = g_idle_add(+[](gpointer d) -> gboolean {
auto& h = *static_cast<Impl*>(d); h.flush_text_id = 0; h.flush_deferred_text(); return G_SOURCE_REMOVE; }, this); } void native_connect_editor(NativeNode& nat) { auto* foc = gtk_event_controller_focus_new(); nat.focus_controller = foc; g_signal_connect(foc, "enter", G_CALLBACK(+[](GtkEventControllerFocus*, gpointer d) {
auto& n = *static_cast<NativeNode*>(d); auto& st = n.host->require(n.id); st.native_focus = true; n.host->sync_editing_to_scene(n.id, st); }), &nat); g_signal_connect(foc, "leave", G_CALLBACK(+[](GtkEventControllerFocus*, gpointer d) { auto& n = *static_cast<NativeNode*>(d); auto& st = n.host->require(n.id); st.native_focus = false; n.host->sync_editing_to_scene(n.id, st); n.host->schedule_text_flush();
}), &nat); gtk_widget_add_controller(nat.widget, foc); g_signal_connect(gtk_editable_get_delegate(GTK_EDITABLE(nat.widget)), "preedit-changed", G_CALLBACK(+[](GtkText*, const char* pre, gpointer d) { auto& n = *static_cast<NativeNode*>(d); auto& st = n.host->require(n.id); st.native_marked = pre && *pre; n.host->sync_editing_to_scene(n.id, st); if (!st.native_marked) n.host->schedule_text_flush(); }), &nat); }
void native_apply_scroll(NativeNode& nat, size_t axis) { auto& b = nat.scroll[axis]; const auto c = get_presented(nat.id); b.setting = true; gtk_adjustment_set_value(b.adjustment, axis == 0 ? c.scroll_x : c.scroll_y); b.effective = gtk_adjustment_get_value(b.adjustment); b.setting = false; } static void native_disconnect_adjustment(NativeNode::ScrollAxis& b) {
if (!b.adjustment) { return; } g_signal_handler_disconnect(b.adjustment, b.changed_handler); g_signal_handler_disconnect(b.adjustment, b.value_handler); g_clear_object(&b.adjustment); } void native_bind_adjustment(NativeNode::ScrollAxis& b) { auto& nat = *b.node; auto* sc = GTK_SCROLLED_WINDOW(nat.widget); auto* adj = b.index == 0 ? gtk_scrolled_window_get_hadjustment(sc) : gtk_scrolled_window_get_vadjustment(sc);
if (adj == b.adjustment) { return; } native_disconnect_adjustment(b); b.adjustment = GTK_ADJUSTMENT(g_object_ref(adj)); b.changed_handler = g_signal_connect(adj, "changed", G_CALLBACK(+[](GtkAdjustment*, gpointer d) { auto& x = *static_cast<NativeNode::ScrollAxis*>(d); x.node->host->native_apply_scroll(*x.node, x.index);
}), &b); b.value_handler = g_signal_connect(adj, "value-changed", G_CALLBACK(+[](GtkAdjustment* a, gpointer d) { auto& x = *static_cast<NativeNode::ScrollAxis*>(d); const double val = gtk_adjustment_get_value(a); if (x.setting || val == x.effective) { return; } x.effective = val;
auto& nat = *x.node; auto& st = nat.host->require(nat.id); const float off = float(val); if (x.index == 0) st.node.composite.scroll_x = off; else st.node.composite.scroll_y = off; (void)kova_scene_set_scroll_offset(nat.host->scene, nat.id, st.node.composite.scroll_x, st.node.composite.scroll_y);
if (nat.host->native_scroll_handler) nat.host->native_scroll_handler(nat.id, x.index == 0 ? ui::ScrollAxis::X : ui::ScrollAxis::Y, off); }), &b); native_apply_scroll(nat, b.index); } void native_connect_scroll(NativeNode& nat) { for (size_t ax = 0; ax < 2; ++ax) { auto& b = nat.scroll[ax]; b.node = &nat; b.index = ax;
b.notify_handler = g_signal_connect(nat.widget, ax == 0 ? "notify::hadjustment" : "notify::vadjustment", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer d) { auto& x = *static_cast<NativeNode::ScrollAxis*>(d); x.node->host->native_bind_adjustment(x); }), &b); native_bind_adjustment(b); } } void native_show_confirmation() { auto* ban = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8); gtk_widget_add_css_class(ban, "osd");
gtk_widget_set_halign(ban, GTK_ALIGN_CENTER); gtk_widget_set_valign(ban, GTK_ALIGN_START); gtk_widget_set_margin_top(ban, 12); auto* lbl = gtk_label_new(confirmation_prompt.c_str()); gtk_label_set_wrap(GTK_LABEL(lbl), TRUE); gtk_box_append(GTK_BOX(ban), lbl); auto* deny = gtk_button_new_with_label("Deny"); auto* allow = gtk_button_new_with_label("Allow");
for (auto* btn : {deny, allow}) { gtk_widget_set_focusable(btn, FALSE); gtk_widget_set_focus_on_click(btn, FALSE); gtk_box_append(GTK_BOX(ban), btn); } g_signal_connect(deny, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) { static_cast<Impl*>(d)->finish_confirmation(ui::AgentDecision::Deny); }), this);
g_signal_connect(allow, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) { static_cast<Impl*>(d)->finish_confirmation(ui::AgentDecision::Allow); }), this); native_confirmation = ban; gtk_overlay_add_overlay(GTK_OVERLAY(native_overlay_widget), ban); } static GtkAccessibleRole native_role(Role r) {
#if GTK_CHECK_VERSION(4, 14, 0)
constexpr auto kPara = GTK_ACCESSIBLE_ROLE_PARAGRAPH;
#else
constexpr auto kPara = GTK_ACCESSIBLE_ROLE_LABEL;
#endif
static constexpr std::array<GtkAccessibleRole, 26> kRoles{ GTK_ACCESSIBLE_ROLE_NONE, GTK_ACCESSIBLE_ROLE_GROUP, GTK_ACCESSIBLE_ROLE_HEADING, GTK_ACCESSIBLE_ROLE_LABEL, GTK_ACCESSIBLE_ROLE_BUTTON, GTK_ACCESSIBLE_ROLE_LINK, GTK_ACCESSIBLE_ROLE_IMG, GTK_ACCESSIBLE_ROLE_LIST, GTK_ACCESSIBLE_ROLE_LIST_ITEM, GTK_ACCESSIBLE_ROLE_OPTION, GTK_ACCESSIBLE_ROLE_TEXT_BOX, GTK_ACCESSIBLE_ROLE_DIALOG,
GTK_ACCESSIBLE_ROLE_STATUS, GTK_ACCESSIBLE_ROLE_MENU, GTK_ACCESSIBLE_ROLE_MENU_ITEM, GTK_ACCESSIBLE_ROLE_TAB_LIST, GTK_ACCESSIBLE_ROLE_TAB, GTK_ACCESSIBLE_ROLE_TAB_PANEL, GTK_ACCESSIBLE_ROLE_TREE, GTK_ACCESSIBLE_ROLE_TREE_ITEM, GTK_ACCESSIBLE_ROLE_TABLE, GTK_ACCESSIBLE_ROLE_ROW, GTK_ACCESSIBLE_ROLE_CELL, GTK_ACCESSIBLE_ROLE_COLUMN_HEADER, GTK_ACCESSIBLE_ROLE_SEPARATOR, kPara}; const auto idx = static_cast<size_t>(r);
return idx < kRoles.size() ? kRoles[idx] : GTK_ACCESSIBLE_ROLE_NONE; } size_t native_present_gpu_frames() { size_t c = 0; for (const auto& [id, m] : gpu_mounts) c += m->present(require(id).node.bounds); return c; } static gboolean frame_tick(GtkWidget*, GdkFrameClock* clk, gpointer d) { auto& s = *static_cast<Impl*>(d); s.native_present_gpu_frames();
const int64_t now = gdk_frame_clock_get_frame_time(clk); if (!s.last_tick_us) { s.last_tick_us = now; return G_SOURCE_CONTINUE; } const int64_t dt = std::max<int64_t>(0, now - s.last_tick_us); s.last_tick_us = now; s.advance_clock(dt * 1000); return G_SOURCE_CONTINUE; } void native_create_node(NodeId id) { if (native_nodes.contains(id)) { return; } const auto& n = require(id).node;
NativeNode nat; switch (n.primitive) { case PrimitiveKind::View: nat.widget = nat.surface = gtk_fixed_new(); break; case PrimitiveKind::Text: nat.widget = GTK_WIDGET(g_object_new(kova_gtk_text_get_type(), nullptr)); break; case PrimitiveKind::Image: nat.widget = gtk_picture_new(); break; case PrimitiveKind::Scroll: case PrimitiveKind::VirtualList: nat.widget = gtk_scrolled_window_new();
gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(nat.widget), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC); nat.surface = gtk_fixed_new(); gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(nat.widget), nat.surface); break; case PrimitiveKind::Input: nat.widget = gtk_entry_new(); break; case PrimitiveKind::Canvas: nat.widget = gtk_drawing_area_new();
gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(nat.widget), draw_canvas, nullptr, nullptr); break; case PrimitiveKind::Overlay: nat.widget = gtk_overlay_new(); nat.surface = gtk_fixed_new(); gtk_overlay_set_child(GTK_OVERLAY(nat.widget), nat.surface); break; }
nat.mount = static_cast<KovaGtkMount*>(g_object_new(kova_gtk_mount_get_type(), nullptr)); g_object_ref_sink(nat.mount); nat.mount->repaint_boundary = n.repaint_boundary; if (const auto& g = require(id).gpu; g && g->texture) g_set_object(&nat.mount->gpu_texture, g->texture.get()); gtk_widget_set_parent(nat.widget, GTK_WIDGET(nat.mount));
g_object_set(G_OBJECT(nat.widget), "accessible-role", int(native_role(n.role)), nullptr); gtk_accessible_update_property(GTK_ACCESSIBLE(nat.widget), GTK_ACCESSIBLE_PROPERTY_LABEL, n.name.empty() ? nullptr : n.name.c_str(), -1); if (n.accessibility.heading_level)
gtk_accessible_update_property(GTK_ACCESSIBLE(nat.widget), GTK_ACCESSIBLE_PROPERTY_LEVEL, int(*n.accessibility.heading_level), -1); if (!n.accessibility.role_description.empty()) gtk_accessible_update_property(GTK_ACCESSIBLE(nat.widget), GTK_ACCESSIBLE_PROPERTY_ROLE_DESCRIPTION, n.accessibility.role_description.c_str(), -1);
nat.host = this; nat.id = id; auto& mounted = native_nodes.emplace(id, std::move(nat)).first->second; if (n.primitive == PrimitiveKind::Input) native_connect_editor(mounted); if (GTK_IS_SCROLLED_WINDOW(mounted.widget)) { native_connect_scroll(mounted); } native_apply_css(id); if (auto c = require(id).text_input) native_bind_text_input(id, std::move(c)); }
void native_bind_text_input(NodeId id, std::shared_ptr<const ui::TextInputClient> c) { const auto it = native_nodes.find(id); if (it == native_nodes.end()) return; if (auto prev = std::exchange(it->second.text_input, nullptr)) { prev->disconnect(true); } if (!c) return; auto in = std::make_shared<GtkSurfaceInput>(it->second.widget, std::move(c)); it->second.text_input = in; in->attach(); }
static void native_remove_style_provider(GtkWidget* w, GtkCssProvider*& p) { if (!p) { return; } gtk_style_context_remove_provider_for_display(gtk_widget_get_display(w), GTK_STYLE_PROVIDER(p)); g_clear_object(&p); } static const std::string& native_style_class(NativeNode& nat) { if (nat.style_class.empty()) { nat.style_class = "kova-paint-" + std::to_string(reinterpret_cast<uintptr_t>(nat.widget));
gtk_widget_add_css_class(nat.widget, nat.style_class.c_str()); } return nat.style_class; } static void native_install_style_provider(GtkWidget* w, GtkCssProvider*& p, const std::string& rules, guint prio) { auto* next = gtk_css_provider_new();
#if GTK_CHECK_VERSION(4, 12, 0)
gtk_css_provider_load_from_string(next, rules.c_str());
#else
gtk_css_provider_load_from_data(next, rules.c_str(), rules.size());
#endif
native_remove_style_provider(w, p); p = next; gtk_style_context_add_provider_for_display(gtk_widget_get_display(w), GTK_STYLE_PROVIDER(p), prio); } void native_destroy_node(NodeId id) { const auto it = native_nodes.find(id); if (it == native_nodes.end()) return; auto& nat = it->second; if (auto in = std::exchange(nat.text_input, nullptr)) in->disconnect(false);
hatches.revoke(nat.hatch); gpu_mounts.erase(id); if (nat.focus_controller) { g_signal_handlers_disconnect_by_data(nat.focus_controller, &nat); g_signal_handlers_disconnect_by_data(gtk_editable_get_delegate(GTK_EDITABLE(nat.widget)), &nat); if (auto st = nodes.find(id); st != nodes.end()) st->second.native_focus = st->second.native_marked = false; } if (GTK_IS_SCROLLED_WINDOW(nat.widget)) {
for (auto& b : nat.scroll) { g_signal_handler_disconnect(nat.widget, b.notify_handler); native_disconnect_adjustment(b); } } native_remove_style_provider(nat.widget, nat.paint_provider); native_remove_style_provider(nat.widget, nat.font_provider); GtkWidget* m = GTK_WIDGET(nat.mount); if (auto* p = gtk_widget_get_parent(m)) gtk_fixed_remove(GTK_FIXED(p), m);
g_object_unref(m); native_nodes.erase(it); } void native_apply_css(NodeId id) { const auto it = native_nodes.find(id); if (it == native_nodes.end() || !it->second.widget) return; const auto& want = require(id).node.gtk_css_class; auto& cur = it->second.applied_css; if (want == cur) { return; } if (!cur.empty()) gtk_widget_remove_css_class(it->second.widget, cur.c_str());
if (!want.empty()) { gtk_widget_add_css_class(it->second.widget, want.c_str()); } cur = want; } void native_apply_text_layout(NodeId id) { auto& nat = native_nodes.at(id); auto& txt = *reinterpret_cast<KovaGtkText*>(nat.widget); const auto& n = require(id).node; const float w = std::max(0.0f, n.bounds.w - 2 * n.border_width);
const auto* old = txt.layout; if (!old || old->font_token != n.font_token || old->font_size != n.font_size) { std::ostringstream css; css.imbue(std::locale::classic()); css << '.' << native_style_class(nat) << " {font-family:" << text_font_family(n.font_token) << ";font-size:" << n.font_size << "px;font-weight:" << (text_font_semibold(n.font_token) ? 600 : 400) << ";}";
native_install_style_provider(nat.widget, nat.font_provider, css.str(), GTK_STYLE_PROVIDER_PRIORITY_THEME + 1); } else if (old->source == n.text && old->width == w && old->tabular_nums == n.tabular_nums && old->spans == n.text_spans) return; delete std::exchange(txt.layout, new NativeTextLayout{n.text, n.font_token, n.font_size, w, n.tabular_nums, n.text_spans});
txt.context_serial = 0; gtk_widget_queue_draw(nat.widget); } void native_apply_gpu(NodeId id) { const auto it = native_nodes.find(id); if (it == native_nodes.end()) return; const auto& g = require(id).gpu; g_set_object(&it->second.mount->gpu_texture, (g ? g->texture.get() : nullptr)); gtk_widget_queue_draw(GTK_WIDGET(it->second.mount)); } static void native_set_repaint_layer(KovaGtkMount& m, bool en) {
if (m.repaint_boundary == en) { return; } m.repaint_boundary = en; if (!en) { g_clear_pointer(&m.render_node, gsk_render_node_unref); } gtk_widget_queue_draw(GTK_WIDGET(&m)); } void native_apply_paint(NativeNode& nat, const HostNode& n) { const auto& p = n.paint; if (!p.bg && !p.color && n.border_width == 0 && p.radius == 0 && !p.shadow) {
native_remove_style_provider(nat.widget, nat.paint_provider); return; } std::ostringstream css; css.imbue(std::locale::classic()); css << '.' << native_style_class(nat) << " {"; if (p.bg) { css << "background-image:none;background-color:"; write_css_rgba(css, p.bg); css << ';'; } if (p.color) { css << "color:"; write_css_rgba(css, p.color); css << ';'; }
if (n.border_width > 0) { css << "border:" << n.border_width << "px solid "; write_css_rgba(css, p.border_color); css << ';'; } if (p.bg || n.border_width > 0 || p.radius > 0) { css << "border-radius:" << p.radius << "px;"; } constexpr std::string_view sh[] = {"", "0 1px 2px rgba(0,0,0,0.16)", "0 3px 5px rgba(0,0,0,0.22)", "0 6px 10px rgba(0,0,0,0.28)"};
if (p.shadow > 0 && p.shadow < std::size(sh)) { css << "box-shadow:" << sh[p.shadow] << ';'; } css << '}'; native_install_style_provider(nat.widget, nat.paint_provider, css.str(), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1); } void native_apply_presented_composite(NodeId id, const Composite& c) { GtkWidget* w = GTK_WIDGET(native_nodes.at(id).mount); gtk_widget_set_opacity(w, std::clamp(double(c.opacity), 0.0, 1.0));
if (require(id).node.role == Role::TabPanel) gtk_widget_set_visible(w, c.opacity > 0); auto* parent = GTK_FIXED(gtk_widget_get_parent(w)); const auto& b = require(id).node.bounds; const float x = b.x + c.tx, y = b.y + c.ty; if (c.a == 1 && c.b == 0 && c.c == 0 && c.d == 1) { if (x == 0 && y == 0) gtk_fixed_set_child_transform(parent, w, nullptr); else gtk_fixed_move(parent, w, x, y); return; }
graphene_matrix_t m; graphene_matrix_init_from_2d(&m, c.a, c.b, c.c, c.d, x, y); GskTransform* tf = gsk_transform_matrix(nullptr, &m); gtk_fixed_set_child_transform(parent, w, tf); gsk_transform_unref(tf); } void native_sync_node(NodeState& st, uint8_t dirty) { const NodeId id = st.node.id; const auto it = native_nodes.find(id);
if (it == native_nodes.end()) { return; } auto& nat = it->second; if (dirty & kNativeTextDirty) { if (st.node.primitive == PrimitiveKind::Text && st.node.name.empty()) gtk_accessible_update_property(GTK_ACCESSIBLE(nat.widget), GTK_ACCESSIBLE_PROPERTY_LABEL, st.node.text.empty() ? nullptr : st.node.text.c_str(), -1);
else if (st.node.primitive == PrimitiveKind::Input && st.node.text != gtk_editable_get_text(GTK_EDITABLE(nat.widget))) gtk_editable_set_text(GTK_EDITABLE(nat.widget), st.node.text.c_str()); } if (dirty & kNativeBoundsDirty) { const int w = pixel_extent(st.node.bounds.w), h = pixel_extent(st.node.bounds.h); gtk_widget_set_size_request(GTK_WIDGET(nat.mount), w, h);
if (auto g = gpu_mounts.find(id); g != gpu_mounts.end()) gtk_widget_set_size_request(g->second->widget, w, h); } if (dirty & kNativePaintDirty) native_apply_paint(nat, st.node); if (st.node.primitive == PrimitiveKind::Text && (dirty & (kNativeTextDirty | kNativeBoundsDirty))) native_apply_text_layout(id);
if (!(dirty & (kNativeCompositeDirty | kNativeBoundsDirty))) { return; } native_apply_presented_composite(id, get_presented(id)); if (st.node.primitive == PrimitiveKind::Scroll || st.node.primitive == PrimitiveKind::VirtualList) { native_apply_scroll(nat, 0); native_apply_scroll(nat, 1); } } void native_sync_composites() { if (!native_initialized) return;
for (const auto& [id, nat] : native_nodes) { (void)nat; native_apply_presented_composite(id, get_presented(id)); } for (const auto& [id, nat] : native_nodes) { if (nat.text_input && nat.text_input->focused()) { nat.text_input->update_geometry(); break; } } } void native_sync_structure() { std::unordered_map<GtkWidget*, GtkWidget*> prev_sib;
const auto sync = [&](const auto& self, NodeId id, GtkWidget* surf) -> void { native_create_node(id); const auto& nat = native_nodes.at(id); auto*& prev = prev_sib[surf]; GtkWidget* w = GTK_WIDGET(nat.mount); if (!gtk_widget_get_parent(w)) gtk_fixed_put(GTK_FIXED(surf), w, require(id).node.bounds.x, require(id).node.bounds.y);
if (gtk_widget_get_prev_sibling(w) != prev) { gtk_widget_insert_after(w, surf, prev); } prev = w; GtkWidget* child_surf = nat.surface ? nat.surface : surf; if (auto g = gpu_mounts.find(id); nat.surface && g != gpu_mounts.end()) prev_sib[child_surf] = g->second->widget; const uint32_t cnt = kova_scene_paint_children(scene, id, nullptr, 0); std::vector<NodeId> ord(cnt);
if (cnt) { (void)kova_scene_paint_children(scene, id, ord.data(), cnt); } for (NodeId ch : ord) self(self, ch, child_surf); }; if (const NodeId r = kova_scene_root(scene)) sync(sync, r, native_root_widget); } void native_sync_batch() { if (!native_initialized) { return; } if (std::exchange(structural_dirty, false)) native_sync_structure(); for (NodeId id : native_dirty_nodes) {
if (auto it = nodes.find(id); it != nodes.end() && it->second.native_dirty) native_sync_node(it->second, std::exchange(it->second.native_dirty, 0)); } native_dirty_nodes.clear(); native_present_gpu_frames(); for (const auto& [id, nat] : native_nodes) { if (nat.text_input && nat.text_input->focused()) { nat.text_input->update_geometry(); break; } } }
bool native_initialize(std::string* err) { if (native_initialized) { return true; } if (!gtk_init_check() || !gdk_display_get_default()) { if (err) { *err = "gtk_init_check failed; no GTK display is available"; } return false; } native_window_widget = gtk_window_new(); g_object_ref_sink(native_window_widget); gtk_window_set_title(GTK_WINDOW(native_window_widget), "Kova");
gtk_window_set_default_size(GTK_WINDOW(native_window_widget), pixel_extent(view_size.w), pixel_extent(view_size.h)); native_box_widget = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0); native_overlay_widget = gtk_overlay_new(); native_root_widget = gtk_fixed_new(); gtk_overlay_set_child(GTK_OVERLAY(native_overlay_widget), native_root_widget); gtk_box_append(GTK_BOX(native_box_widget), native_overlay_widget);
gtk_window_set_child(GTK_WINDOW(native_window_widget), native_box_widget); native_initialized = true; g_gtk4_native_windows.fetch_add(1, std::memory_order_relaxed); for (auto& [id, st] : nodes) { if (st.gpu && st.gpu->frame.dmabuf) { select_gpu_backing(*st.gpu); } structural_dirty = true; mark_native_dirty(st, 0x0f); } native_sync_batch(); if (confirmation_resolution) native_show_confirmation();
native_tick_id = gtk_widget_add_tick_callback(native_root_widget, frame_tick, this, nullptr); if (err) err->clear(); return true; } void native_shutdown() { auto detached_ctx = own_main_context(); { const std::lock_guard lk(owner_ctx_mutex); detached_ctx = detach_owner_ctx_locked(); desktop_native.store(false, std::memory_order_release); } finish_confirmation(ui::AgentDecision::Cancel); if (native_root_widget && native_tick_id) gtk_widget_remove_tick_callback(native_root_widget, native_tick_id);
native_tick_id = 0; if (flush_text_id) { g_source_remove(flush_text_id); flush_text_id = 0; } hatches.clear(); root_hatch = {}; std::vector<NodeId> ids; ids.reserve(native_nodes.size()); for (const auto& [id, _] : native_nodes) { ids.push_back(id); } for (NodeId id : ids) native_destroy_node(id); gpu_mounts.clear(); if (native_window_widget) {
detail::cancel_native_file_choosers(native_window_widget); gtk_window_destroy(GTK_WINDOW(native_window_widget)); g_object_unref(native_window_widget); g_gtk4_native_windows.fetch_sub(1, std::memory_order_relaxed); } native_window_widget = native_box_widget = native_overlay_widget = native_root_widget = native_confirmation = nullptr;
native_dirty_nodes.clear(); structural_dirty = native_initialized = false; last_tick_us = 0; detached_ctx.reset(); }
#endif
}; Gtk4NativeHost::Gtk4NativeHost(Viewport vp) : impl_(std::make_unique<Impl>(vp)) {} Gtk4NativeHost::~Gtk4NativeHost() = default; Gtk4NativeHost::Gtk4NativeHost(Gtk4NativeHost&&) noexcept = default; Gtk4NativeHost& Gtk4NativeHost::operator=(Gtk4NativeHost&&) noexcept = default; void Gtk4NativeHost::apply_mount_batch(const MountBatch& batch) {
if (!batch.bytes().empty()) impl_->apply_batch(batch); } void Gtk4NativeHost::set_linux_props(NodeId id, const LinuxProps& props) { auto& st = impl_->require(id); std::string next; if (!props.gtk_css_class.empty()) { auto s = sanitize_gtk_css_class(props.gtk_css_class); if (!s) throw std::invalid_argument("invalid GTK4 CSS class"); next = std::move(*s); }
if (next != st.node.gtk_css_class) { st.node.gtk_css_class = std::move(next); ++impl_->stats.css_updates;
#if defined(KOVA_HAVE_GTK4)
impl_->native_apply_css(id);
#endif
} if (st.node.tabular_nums == props.tabular_nums) { return; } st.node.tabular_nums = props.tabular_nums; impl_->update_text_shape(st); ++st.node.paint_revision; impl_->invalidate_layer(st.node.repaint_layer);
#if defined(KOVA_HAVE_GTK4)
if (impl_->native_initialized && st.node.primitive == PrimitiveKind::Text) impl_->native_apply_text_layout(id);
#endif
} const std::string& Gtk4NativeHost::gtk_css_class(NodeId id) const { return impl_->require(id).node.gtk_css_class; } void Gtk4NativeHost::resize(Viewport vp) { if (!kova_scene_valid_viewport(vp.w, vp.h)) { throw std::invalid_argument("invalid GTK4 host viewport"); } impl_->view_size = vp; kova_scene_mark_geometry_dirty(impl_->scene);
#if defined(KOVA_HAVE_GTK4)
if (impl_->native_initialized && impl_->native_window_widget) { gtk_window_set_default_size(GTK_WINDOW(impl_->native_window_widget), Impl::pixel_extent(vp.w), Impl::pixel_extent(vp.h)); gtk_widget_set_size_request(impl_->native_root_widget, Impl::pixel_extent(vp.w), Impl::pixel_extent(vp.h)); }
#endif
} Viewport Gtk4NativeHost::viewport() const noexcept { return impl_->view_size; } NodeId Gtk4NativeHost::root() const noexcept { return kova_scene_root(impl_->scene); } bool Gtk4NativeHost::contains(NodeId id) const noexcept { return kova_scene_contains(impl_->scene, id); } size_t Gtk4NativeHost::node_count() const noexcept { return kova_scene_node_count(impl_->scene); }
const HostNode& Gtk4NativeHost::node(NodeId id) const { return impl_->require(id).node; } std::optional<HostNode> Gtk4NativeHost::find_node(NodeId id) const { const auto it = impl_->nodes.find(id); return it == impl_->nodes.end() ? std::nullopt : std::optional<HostNode>(it->second.node); }
std::vector<NodeId> Gtk4NativeHost::children(NodeId id) const { return impl_->require(id).node.children; } std::vector<NodeId> Gtk4NativeHost::preorder() const { const uint32_t n = kova_scene_preorder(impl_->scene, nullptr, 0); std::vector<NodeId> out(n); if (n) { (void)kova_scene_preorder(impl_->scene, out.data(), n); } return out; } NodeId Gtk4NativeHost::hit_test(float x, float y) const {
return kova_scene_hit_test(impl_->scene, 0.0f, 0.0f, impl_->view_size.w, impl_->view_size.h, x, y, nullptr, nullptr, nullptr); } const HostStats& Gtk4NativeHost::stats() const noexcept { return impl_->stats; } bool Gtk4NativeHost::set_virtual_ax_subtree(NodeId host_node, std::span<const KovaVirtualAxItemC> items) {
if (!kova_scene_set_virtual_ax_subtree(impl_->scene, host_node, items.data(), uint32_t(items.size()))) return false;
#if defined(KOVA_HAVE_GTK4)
if (impl_->native_initialized) if (auto it = impl_->native_nodes.find(host_node); it != impl_->native_nodes.end() && it->second.widget) { std::string active_desc; for (const auto& vi : items) if (vi.flags & 6) { active_desc.assign(vi.label_utf8, vi.label_len); if (vi.flags & 2) break; } gtk_accessible_update_property(GTK_ACCESSIBLE(it->second.widget), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, active_desc.c_str(), -1); }
#endif
return true; } AccessibilityNode Gtk4NativeHost::accessibility_tree() const { const NodeId r = root(); return r ? impl_->accessibility(r) : AccessibilityNode{}; } std::string Gtk4NativeHost::accessibility_tree_json() const { return scene_read_json([&](char* b, size_t c) { return kova_scene_accessibility_json(impl_->scene, false, b, c); }); } std::string Gtk4NativeHost::agent_snapshot() const {
return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_snapshot_json(impl_->scene, b, c); }); } std::string Gtk4NativeHost::agent_query(std::string_view req) const { return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_query_json(impl_->scene, req.data(), req.size(), b, c); }); } std::string Gtk4NativeHost::agent_act(std::string_view req) {
auto res = scene_read_json([&](char* b, size_t c) { return kova_scene_agent_act_json(impl_->scene, req.data(), req.size(), b, c); }); for (auto& [id, st] : impl_->nodes) { impl_->sync_node_from_scene(id, st); } return res; } std::shared_ptr<const Gtk4PreparedText> Gtk4NativeHost::prepare_text( std::string_view txt, uint32_t tok, float sz, float w, bool tab) const {
if (!std::isfinite(sz) || sz <= 0 || !std::isfinite(w) || w < 0) throw std::invalid_argument("invalid GTK4 text measurement"); return impl_->prepare_text(txt, tok, sz, w, tab); } TextMeasurement Gtk4NativeHost::measure_text(std::string_view txt, uint32_t tok, float sz, float w, bool tab) const { return prepare_text(txt, tok, sz, w, tab)->measurement; }
TextMeasurement Gtk4NativeHost::text_measurement(NodeId id) const { return impl_->require(id).node.text_measurement; } bool Gtk4NativeHost::present_confirmation(std::string prompt, std::function<void(ui::AgentDecision)> res) { if (!res || impl_->confirmation_resolution) { return false; } impl_->confirmation_prompt = std::move(prompt); impl_->confirmation_resolution = std::move(res);
#if defined(KOVA_HAVE_GTK4)
if (impl_->native_initialized) impl_->native_show_confirmation();
#endif
return true; } void Gtk4NativeHost::resolve_confirmation(ui::AgentDecision d) { impl_->finish_confirmation(d); } bool Gtk4NativeHost::confirmation_visible() const noexcept { return bool(impl_->confirmation_resolution); } std::string_view Gtk4NativeHost::confirmation_prompt() const noexcept { return impl_->confirmation_prompt; }
void Gtk4NativeHost::set_human_editing(NodeId id, bool focused, bool composing) { auto& st = impl_->require(id); if (st.node.primitive != PrimitiveKind::Input) throw std::invalid_argument("GTK4 editing state requires an Input node"); if (focused) impl_->explicit_focus = id; else if (impl_->explicit_focus == id) impl_->explicit_focus.reset();
if (composing) impl_->explicit_marked = id; else if (impl_->explicit_marked == id) impl_->explicit_marked.reset(); impl_->sync_editing_to_scene(id, st); flush_deferred_text(); } bool Gtk4NativeHost::has_marked_text() const noexcept {
#if defined(KOVA_HAVE_GTK4)
for (const auto& [_, n] : impl_->native_nodes) if (n.text_input && n.text_input->composing()) return true;
#endif
return impl_->explicit_marked.has_value() || std::ranges::any_of(impl_->nodes, [](const auto& p) { return p.second.native_marked; }); } std::optional<NodeId> Gtk4NativeHost::focused_editing_node() const noexcept {
#if defined(KOVA_HAVE_GTK4)
for (const auto& [id, n] : impl_->native_nodes) if (n.text_input && n.text_input->focused()) return id;
#endif
for (const auto& [id, st] : impl_->nodes) { if (st.native_focus) return id; } return impl_->explicit_focus; } void Gtk4NativeHost::end_human_editing() { const auto f = impl_->explicit_focus, m = impl_->explicit_marked; impl_->explicit_focus.reset(); impl_->explicit_marked.reset(); if (f && impl_->nodes.contains(*f)) impl_->sync_editing_to_scene(*f, impl_->nodes.at(*f));
if (m && impl_->nodes.contains(*m)) { impl_->sync_editing_to_scene(*m, impl_->nodes.at(*m)); } flush_deferred_text(); } void Gtk4NativeHost::flush_deferred_text() { impl_->flush_deferred_text(); } size_t Gtk4NativeHost::deferred_text_updates() const noexcept { return kova_scene_deferred_text_count(impl_->scene); } bool Gtk4NativeHost::bind_text_input(NodeId id, std::shared_ptr<const ui::TextInputClient> c) {
const auto it = impl_->nodes.find(id); if (it == impl_->nodes.end() || (c && !c->complete())) return false; if (it->second.node.primitive != PrimitiveKind::Canvas && it->second.node.primitive != PrimitiveKind::View) return false; if (it->second.text_input == c) { return true; } it->second.text_input = c;
#if defined(KOVA_HAVE_GTK4)
impl_->native_bind_text_input(id, std::move(c));
#endif
return true; } bool Gtk4NativeHost::focus_text_input(NodeId id) {
#if defined(KOVA_HAVE_GTK4)
const auto it = impl_->native_nodes.find(id); return it != impl_->native_nodes.end() && it->second.text_input && gtk_widget_grab_focus(it->second.widget);
#else
(void)id; return false;
#endif
} bool Gtk4NativeHost::text_input_composing(NodeId id) const {
#if defined(KOVA_HAVE_GTK4)
const auto it = impl_->native_nodes.find(id); return it != impl_->native_nodes.end() && it->second.text_input && it->second.text_input->composing();
#else
(void)id; return false;
#endif
} Gtk4GpuSurface Gtk4NativeHost::submit_gpu_frame(NodeId id, Gtk4GpuFrame f) { auto& st = impl_->require(id); if (st.node.primitive != PrimitiveKind::Canvas) throw std::invalid_argument("GTK4 GPU frames require a Canvas node"); validate_gpu_frame(f); Impl::GpuAttachment att{std::move(f), {impl_->next_gpu_frame++, f.width, f.height, f.dmabuf.has_value()}};
impl_->select_gpu_backing(att); st.gpu = std::move(att); ++st.node.paint_revision; impl_->invalidate_layer(st.node.repaint_layer);
#if defined(KOVA_HAVE_GTK4)
impl_->native_apply_gpu(id);
#endif
return st.gpu->state; } void Gtk4NativeHost::detach_gpu_surface(NodeId id) { auto& st = impl_->require(id); if (!st.gpu) return; st.gpu.reset(); ++st.node.paint_revision; impl_->invalidate_layer(st.node.repaint_layer);
#if defined(KOVA_HAVE_GTK4)
impl_->native_apply_gpu(id);
#endif
} std::optional<Gtk4GpuSurface> Gtk4NativeHost::gpu_surface(NodeId id) const { const auto& g = impl_->require(id).gpu; return g ? std::optional(g->state) : std::nullopt; } void Gtk4NativeHost::set_portal_backend(std::shared_ptr<Gtk4PortalBackend> b) { impl_->portal_backend = std::move(b); } void Gtk4NativeHost::choose_file(Gtk4FileDialogRequest req, Gtk4FileDialogCompletion cb) {
if (!cb) { throw std::invalid_argument("GTK4 file chooser requires a completion"); } if (!impl_->portal_backend) { cb({}); return; } _GtkWidget* p = nullptr;
#if defined(KOVA_HAVE_GTK4)
p = native_window();
#endif
impl_->portal_backend->choose_file(std::move(req), p, std::move(cb)); } Gtk4PortalSettings Gtk4NativeHost::read_portal_settings(std::string_view ns) const { return impl_->portal_backend ? impl_->portal_backend->read_settings(ns) : Gtk4PortalSettings{}; }
void Gtk4NativeHost::advance_frame_clock(std::chrono::nanoseconds el) { impl_->advance_clock(el.count()); } void Gtk4NativeHost::step_frame_clock() { impl_->step_all_springs();
#if defined(KOVA_HAVE_GTK4)
impl_->native_sync_composites();
#endif
} Composite Gtk4NativeHost::presented_composite(NodeId id) const { return impl_->get_presented(id); } bool Gtk4NativeHost::springs_animating() const noexcept { return kova_scene_springs_active(impl_->scene); } std::optional<GskLayer> Gtk4NativeHost::gsk_layer(NodeId b) const { const auto it = impl_->layers.find(b); if (it == impl_->layers.end()) return std::nullopt;
auto out = it->second; out.nodes = 0; for (const auto& [_, st] : impl_->nodes) if (st.node.repaint_layer == b) ++out.nodes; return out; } std::vector<GskLayer> Gtk4NativeHost::gsk_layers() const { std::vector<GskLayer> out; out.reserve(impl_->layers.size()); for (const auto& [b, ly] : impl_->layers) {
auto s = ly; s.nodes = 0; for (const auto& [_, st] : impl_->nodes) if (st.node.repaint_layer == b) ++s.nodes; out.push_back(s); } return out; } uint64_t Gtk4NativeHost::gsk_render_node_id(NodeId b) const { const auto it = impl_->layers.find(b); return it == impl_->layers.end() ? 0 : it->second.render_node_id; } void Gtk4NativeHost::reset() noexcept { impl_->finish_confirmation(ui::AgentDecision::Cancel);
#if defined(KOVA_HAVE_GTK4)
impl_->native_shutdown();
#endif
kova_scene_clear(impl_->scene); impl_->nodes.clear(); impl_->shape_dirty.clear(); impl_->layers.clear(); impl_->explicit_focus.reset(); impl_->explicit_marked.reset(); impl_->stats = {}; impl_->next_gsk_render_id = 1; impl_->next_gpu_frame = 1; impl_->pending_frame_ns = 0; }
#if defined(KOVA_HAVE_GTK4)
void Gtk4NativeHost::set_native_scroll_handler(std::function<void(NodeId, ui::ScrollAxis, float)> h) { impl_->native_scroll_handler = std::move(h); } bool Gtk4NativeHost::initialize_native(std::string* err) { return impl_->native_initialize(err); } void Gtk4NativeHost::shutdown_native() noexcept { impl_->native_shutdown(); for (auto& [id, st] : impl_->nodes) impl_->sync_editing_to_scene(id, st);
if (kova_scene_deferred_text_count(impl_->scene)) impl_->flush_deferred_text(); } void Gtk4NativeHost::present_native() { if (!impl_->native_initialized || !impl_->native_window_widget) throw std::logic_error("GTK4 native host is not initialized"); gtk_window_present(GTK_WINDOW(impl_->native_window_widget)); } bool Gtk4NativeHost::native_ready() const noexcept { return impl_->native_initialized; }
_GtkWidget* Gtk4NativeHost::native_window() const noexcept { return impl_->native_window_widget; } _GtkWidget* Gtk4NativeHost::native_root() const noexcept { return impl_->native_root_widget; } _GtkWidget* Gtk4NativeHost::native_widget(NodeId id) const noexcept { const auto it = impl_->native_nodes.find(id); return it == impl_->native_nodes.end() ? nullptr : it->second.widget; }
_GtkIMContext* Gtk4NativeHost::native_input_context(NodeId id) const noexcept { const auto it = impl_->native_nodes.find(id); return (it != impl_->native_nodes.end() && it->second.text_input) ? it->second.text_input->context() : nullptr; } _GtkWidget* gtk4_view(ui::HatchView<ui::Gtk4View> v) noexcept { return reinterpret_cast<_GtkWidget*>(v.raw()); }
ui::Hatch<ui::Gtk4View> Gtk4NativeHost::hatch(NodeId id) { if (!impl_->native_initialized) { return {}; } if (!id) { if (!impl_->root_hatch.key()) impl_->root_hatch = impl_->hatches.publish<ui::Gtk4View>(reinterpret_cast<uintptr_t>(impl_->native_root_widget)); return impl_->root_hatch; } const auto it = impl_->native_nodes.find(id); if (it == impl_->native_nodes.end()) return {};
if (!it->second.hatch.key()) it->second.hatch = impl_->hatches.publish<ui::Gtk4View>(reinterpret_cast<uintptr_t>(it->second.widget)); return it->second.hatch; } void Gtk4NativeHost::set_gpu_view(NodeId id, std::shared_ptr<ui::GpuViewHost> v, Gtk4GpuPresentation pres) { const auto& nat = impl_->native_nodes.at(id); const auto& n = impl_->require(id).node;
if (const auto prev = impl_->gpu_mounts.find(id); prev != impl_->gpu_mounts.end() && prev->second->host == v) return; if (v && !nat.surface && n.primitive != PrimitiveKind::Canvas) throw std::invalid_argument("GPU view requires a GTK4 child container or Canvas"); if (v && std::ranges::any_of(impl_->gpu_mounts, [&](const auto& e) { return e.second->host == v; }))
{ throw std::invalid_argument("GpuViewHost is already mounted"); } impl_->gpu_mounts.erase(id); if (v) { auto m = std::make_unique<GtkGpuMount>(std::move(v), nat.surface ? nat.surface : GTK_WIDGET(nat.mount), pres); gtk_widget_set_size_request(m->widget, Impl::pixel_extent(n.bounds.w), Impl::pixel_extent(n.bounds.h)); m->present(n.bounds);
impl_->gpu_mounts.emplace(id, std::move(m)); } } size_t Gtk4NativeHost::present_gpu_frames() { return impl_->native_present_gpu_frames(); } _GskRenderNode* Gtk4NativeHost::native_render_node(NodeId b) const noexcept { const auto it = impl_->native_nodes.find(b); return it == impl_->native_nodes.end() ? nullptr : it->second.mount->render_node; }
_GdkTexture* Gtk4NativeHost::native_gpu_texture(NodeId id) const noexcept { const auto it = impl_->nodes.find(id); return (it != impl_->nodes.end() && it->second.gpu) ? it->second.gpu->texture.get() : nullptr; } unsigned Gtk4NativeHost::native_accessible_role(NodeId id) const noexcept { const auto it = impl_->nodes.find(id);
return it == impl_->nodes.end() ? unsigned(GTK_ACCESSIBLE_ROLE_NONE) : unsigned(Impl::native_role(it->second.node.role)); } TextMeasurement Gtk4NativeHost::native_text_measurement(NodeId id) const { if (impl_->require(id).node.primitive == PrimitiveKind::Text) { if (auto* t = reinterpret_cast<KovaGtkText*>(native_widget(id)); t && t->layout) return pango_text_measurement(kova_gtk_text_prepare(*t)); }
return text_measurement(id); } _GskRenderNode* gtk4_text_render_node(const Gtk4PreparedText& txt, uint32_t rgba) { const auto c = host_rgba8(rgba); return text_render_node(txt, {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f}); }
#endif
uint32_t Gtk4NativeHost::active_native_window_count() noexcept { return g_gtk4_native_windows.load(std::memory_order_relaxed); } void Gtk4NativeHost::set_scale_factor(float s) { if (!std::isfinite(s) || s <= 0.0f || s > 8.0f) throw std::invalid_argument("invalid GTK4 scale"); impl_->scale_override = s; }
Gtk4HostError Gtk4NativeHost::open_desktop_window(bool native_req, std::string* reason) { if (impl_->desktop_open.load(std::memory_order_acquire)) (void)close_desktop_window(); if (!native_req) {
std::unique_lock lk(impl_->owner_ctx_mutex); impl_->owner_tid = std::this_thread::get_id(); impl_->desktop_native.store(false, std::memory_order_release); impl_->desktop_gen.fetch_add(1, std::memory_order_acq_rel); impl_->desktop_open.store(true, std::memory_order_release);
#if defined(KOVA_HAVE_GTK4)
auto prev_ctx = impl_->detach_owner_ctx_locked();
#endif
lk.unlock(); if (reason) reason->clear(); return Gtk4HostError::None; }
const char *d_env = std::getenv("DISPLAY"), *w_env = std::getenv("WAYLAND_DISPLAY"); if ((!d_env || !*d_env) && (!w_env || !*w_env)) { if (reason) *reason = "DISPLAY and WAYLAND_DISPLAY are unset; native GTK4 window unavailable"; return Gtk4HostError::MissingDisplayEnv; }
#if !defined(KOVA_HAVE_GTK4)
if (reason) *reason = "GTK4 native host was disabled at compile time"; return Gtk4HostError::Gtk4Disabled;
#else
if (!initialize_native(reason)) return Gtk4HostError::BackendInitFailed; auto local_ctx = Impl::own_main_context(g_main_context_ref_thread_default()); auto prev_ctx = Impl::own_main_context(); gtk_widget_set_size_request(impl_->native_root_widget, Impl::pixel_extent(impl_->view_size.w), Impl::pixel_extent(impl_->view_size.h));
{ const std::lock_guard lk(impl_->owner_ctx_mutex); impl_->owner_tid = std::this_thread::get_id(); prev_ctx = impl_->publish_owner_ctx_locked(local_ctx.get()); impl_->desktop_native.store(true, std::memory_order_release); impl_->desktop_gen.fetch_add(1, std::memory_order_acq_rel); impl_->desktop_open.store(true, std::memory_order_release); } prev_ctx.reset(); present_native(); for (int i = 0; i < 80 && impl_->native_window_widget && !gtk_widget_get_mapped(impl_->native_window_widget); ++i) { if (!g_main_context_iteration(local_ctx.get(), FALSE)) g_usleep(4000); } for (int i = 0; i < 8; ++i) g_main_context_iteration(local_ctx.get(), FALSE); return Gtk4HostError::None;
#endif
} Gtk4HostError Gtk4NativeHost::close_desktop_window() noexcept {
std::unique_lock lk(impl_->owner_ctx_mutex); if (!impl_->desktop_open.exchange(false, std::memory_order_acq_rel)) return Gtk4HostError::Inactive; impl_->desktop_gen.fetch_add(1, std::memory_order_acq_rel); impl_->desktop_native.store(false, std::memory_order_release);
#if defined(KOVA_HAVE_GTK4)
auto ctx = impl_->detach_owner_ctx_locked(); lk.unlock(); shutdown_native(); if (ctx) { for (int i = 0; i < 8; ++i) g_main_context_iteration(ctx.get(), FALSE); }
#endif
return Gtk4HostError::None; } bool Gtk4NativeHost::wake_desktop_loop(uint64_t gen) noexcept {
std::unique_lock lk(impl_->owner_ctx_mutex); if (!impl_->desktop_open.load(std::memory_order_acquire)) return false; const uint64_t cur = impl_->desktop_gen.load(std::memory_order_acquire); if (gen != 0 && gen != cur) return false; impl_->wake_seq.fetch_add(1, std::memory_order_acq_rel);
#if defined(KOVA_HAVE_GTK4)
auto ctx = impl_->acquire_owner_ctx_locked(); lk.unlock(); if (ctx) g_main_context_wakeup(ctx.get());
#endif
return true; } Gtk4HostError Gtk4NativeHost::pump_desktop_loop([[maybe_unused]] uint32_t max_steps) {
std::unique_lock lk(impl_->owner_ctx_mutex); if (!impl_->desktop_open.load(std::memory_order_acquire)) return Gtk4HostError::Inactive; if (std::this_thread::get_id() != impl_->owner_tid) return Gtk4HostError::WrongThread;
#if defined(KOVA_HAVE_GTK4)
auto ctx = impl_->desktop_native.load() ? impl_->acquire_owner_ctx_locked() : Impl::own_main_context(); lk.unlock(); if (ctx) { for (uint32_t i = 0; i < max_steps; ++i) { if (!g_main_context_iteration(ctx.get(), FALSE)) break; } }
#endif
return Gtk4HostError::None; } Gtk4HostSnapshot Gtk4NativeHost::desktop_snapshot() const noexcept { Gtk4HostSnapshot s{}; s.native_windows = active_native_window_count(); s.generation = impl_->desktop_gen.load(); s.wake_count = impl_->wake_seq.load();
s.logical_w = int32_t(std::lround(impl_->view_size.w)); s.logical_h = int32_t(std::lround(impl_->view_size.h)); s.scale = impl_->scale_override > 0.0f ? impl_->scale_override : 1.0f;
#if defined(KOVA_HAVE_GTK4)
if (impl_->desktop_native.load() && impl_->native_initialized && impl_->native_window_widget) { GdkDisplay* d = gtk_widget_get_display(impl_->native_window_widget); const char* tn = d ? G_OBJECT_TYPE_NAME(d) : ""; s.backend = std::strstr(tn, "Wayland") ? Gtk4DisplayBackend::Wayland : (std::strstr(tn, "X11") ? Gtk4DisplayBackend::X11 : Gtk4DisplayBackend::Other);
s.fractional_scale = (s.backend == Gtk4DisplayBackend::Wayland); s.mapped = gtk_widget_get_mapped(impl_->native_window_widget); s.present_clock = gtk_widget_get_frame_clock(impl_->native_window_widget) != nullptr; if (impl_->scale_override <= 0.0f) s.scale = float(std::max(1, gtk_widget_get_scale_factor(impl_->native_window_widget)));
const int ww = gtk_widget_get_width(impl_->native_root_widget), wh = gtk_widget_get_height(impl_->native_root_widget); if (ww > 0 && wh > 0 && impl_->view_size.w <= 0) { s.logical_w = ww; s.logical_h = wh; } }
#endif
s.physical_w = uint32_t(std::max(1L, std::lround(s.logical_w * s.scale))); s.physical_h = uint32_t(std::max(1L, std::lround(s.logical_h * s.scale))); return s; } bool Gtk4NativeHost::capture_presented_rgba(std::vector<uint8_t>& out, uint32_t* ow, uint32_t* oh) {
#if defined(KOVA_HAVE_GTK4)
if (!impl_->native_initialized || !impl_->native_window_widget) return false; (void)pump_desktop_loop(16); const auto snap_info = desktop_snapshot(); const uint32_t w = uint32_t(std::max(1, snap_info.logical_w)), h = uint32_t(std::max(1, snap_info.logical_h)); GskRenderer* ren = gtk_native_get_renderer(GTK_NATIVE(impl_->native_window_widget)); if (!ren || !gsk_renderer_is_realized(ren)) return false;
GdkPaintable* pt = gtk_widget_paintable_new(impl_->native_window_widget); GtkSnapshot* gs = gtk_snapshot_new(); gdk_paintable_snapshot(pt, gs, double(w), double(h)); g_object_unref(pt); GskRenderNode* rn = gtk_snapshot_free_to_node(gs); out.assign(size_t(w) * h * 4u, 0); if (ow) *ow = w; if (oh) *oh = h; if (!rn) return true;
const graphene_rect_t vp{{0, 0}, {float(w), float(h)}}; GdkTexture* tex = gsk_renderer_render_texture(ren, rn, &vp); gsk_render_node_unref(rn); if (!tex) return false; gdk_texture_download(tex, out.data(), size_t(w) * 4u); g_object_unref(tex); for (size_t i = 0; i + 3 < out.size(); i += 4) std::swap(out[i], out[i + 2]); return true;
#else
(void)out; (void)ow; (void)oh; return false;
#endif
} extern "C" {
void* kova_gtk4_desktop_new(int32_t w, int32_t h) noexcept {
    if (w <= 0 || h <= 0) return nullptr;
    try { return new Gtk4NativeHost({float(w), float(h)}); } catch (...) { return nullptr; }
}
void kova_gtk4_desktop_free(void* h) noexcept {
    if (!h) return;
    try { delete static_cast<Gtk4NativeHost*>(h); } catch (...) {}
}
uint32_t kova_gtk4_desktop_open(void* h, bool nat, char* err, size_t cap) noexcept {
    auto write_err = [&](std::string_view msg) noexcept {
        if (err && cap) {
            const size_t n = std::min(cap - 1, msg.size());
            if (n > 0) std::memcpy(err, msg.data(), n);
            err[n] = 0;
        }
    };
    if (cap > 0 && !err) return uint32_t(Gtk4HostError::InvalidExtent);
    if (!h) { write_err("null GTK4 host"); return uint32_t(Gtk4HostError::Inactive); }
    try {
        std::string r;
        auto rc = static_cast<Gtk4NativeHost*>(h)->open_desktop_window(nat, &r);
        write_err(r);
        return uint32_t(rc);
    } catch (...) {
        write_err("GTK4 open_desktop_window threw exception");
        return uint32_t(Gtk4HostError::BackendInitFailed);
    }
}
uint32_t kova_gtk4_desktop_close(void* h) noexcept {
    if (!h) return uint32_t(Gtk4HostError::Inactive);
    try { return uint32_t(static_cast<Gtk4NativeHost*>(h)->close_desktop_window()); } catch (...) { return uint32_t(Gtk4HostError::Inactive); }
}
uint32_t kova_gtk4_desktop_pump(void* h, uint32_t steps) noexcept {
    if (!h) return uint32_t(Gtk4HostError::Inactive);
    try { return uint32_t(static_cast<Gtk4NativeHost*>(h)->pump_desktop_loop(steps)); } catch (...) { return uint32_t(Gtk4HostError::BackendInitFailed); }
}
bool kova_gtk4_desktop_wake(void* h, uint64_t gen) noexcept {
    if (!h) return false;
    try { return static_cast<Gtk4NativeHost*>(h)->wake_desktop_loop(gen); } catch (...) { return false; }
}
void kova_gtk4_desktop_resize(void* h, int32_t w, int32_t h_px, float sc) noexcept {
    if (!h || w <= 0 || h_px <= 0 || !std::isfinite(sc) || sc <= 0.0f || sc > 8.0f) return;
    try {
        auto* p = static_cast<Gtk4NativeHost*>(h);
        p->set_scale_factor(sc);
        p->resize({float(w), float(h_px)});
        for (int i = 0; i < 10; ++i) { (void)p->pump_desktop_loop(8); }
    } catch (...) {}
}
uint32_t kova_gtk4_desktop_backend(const void* h) noexcept {
    if (!h) return uint32_t(Gtk4DisplayBackend::Headless);
    try { return uint32_t(static_cast<const Gtk4NativeHost*>(h)->desktop_snapshot().backend); } catch (...) { return uint32_t(Gtk4DisplayBackend::Headless); }
}
uint32_t kova_gtk4_desktop_native_count(void) noexcept {
    try { return Gtk4NativeHost::active_native_window_count(); } catch (...) { return 0; }
}
uint64_t kova_gtk4_desktop_generation(const void* h) noexcept {
    if (!h) return 0;
    try { return static_cast<const Gtk4NativeHost*>(h)->desktop_snapshot().generation; } catch (...) { return 0; }
}
uint64_t kova_gtk4_desktop_wakes(const void* h) noexcept {
    if (!h) return 0;
    try { return static_cast<const Gtk4NativeHost*>(h)->desktop_snapshot().wake_count; } catch (...) { return 0; }
}
bool kova_gtk4_desktop_mapped(const void* h) noexcept {
    if (!h) return false;
    try { return static_cast<const Gtk4NativeHost*>(h)->desktop_snapshot().mapped; } catch (...) { return false; }
}
uint32_t kova_gtk4_desktop_phys_w(const void* h) noexcept {
    if (!h) return 0;
    try { return static_cast<const Gtk4NativeHost*>(h)->desktop_snapshot().physical_w; } catch (...) { return 0; }
}
bool kova_gtk4_desktop_paint_and_hash(void* h, uint32_t bg_rgba, const char* txt, uint64_t* out_hash) noexcept {
    if (out_hash) *out_hash = 0;
    if (!h || !out_hash) return false;
    try {
        auto* host = static_cast<Gtk4NativeHost*>(h);
        ui::FrameArena ar;
        const auto vp = host->viewport();
        auto mk = [&](NodeId id, NodeId p, PrimitiveKind pk, Role rl, Rect b, uint32_t bg, std::string_view t) {
            KovaMountOp c{}; c.opcode = KOVA_MOUNT_CREATE_NODE; c.node_id = id; c.payload.create = {{p, 0}, id, uint8_t(pk), uint8_t(rl), 0, 0, ar.copy_string("n"), {}};
            KovaMountOp bd{}; bd.opcode = KOVA_MOUNT_SET_BOUNDS; bd.node_id = id; bd.payload.bounds = {b, 0, 0};
            KovaMountOp pt{}; pt.opcode = KOVA_MOUNT_SET_PAINT; pt.node_id = id; pt.payload.paint = {bg, 0xffffffffu, 0, 0, 0, 0};
            if (!host->contains(id)) ar.push(c);
            ar.push(bd);
            ar.push(pt);
            if (!t.empty()) { KovaMountOp tx{}; tx.opcode = KOVA_MOUNT_SET_TEXT; tx.node_id = id; tx.payload.text = {ar.copy_string(t), 0, 18.0f, 0, 0, 0, 0}; ar.push(tx); }
        };
        mk(1, 0, PrimitiveKind::View, Role::Group, {0, 0, vp.w, vp.h}, bg_rgba, {});
        mk(2, 1, PrimitiveKind::Input, Role::TextBox, {16, 16, std::max(80.0f, vp.w - 32.0f), 36}, 0x1e293bff, txt ? txt : "");
        host->apply(ar.seal());
        (void)host->pump_desktop_loop(20);
        std::vector<uint8_t> px;
        uint32_t pw = 0, ph = 0;
        if (!host->capture_presented_rgba(px, &pw, &ph) || px.empty()) return false;
        uint64_t fnv = 1469598103934665603ull;
        for (uint8_t b : px) { fnv ^= b; fnv *= 1099511628211ull; }
        *out_hash = fnv;
        return true;
    } catch (...) {
        *out_hash = 0;
        return false;
    }
}
} }
