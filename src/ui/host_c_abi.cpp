#include "kova/ffi/kova_ui_host_abi.h"

#include "kova/ui/canvas.hpp"
#include "kova/ui/sim_window.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct kova_ui_host {
    kova::ui::SimWindow window;
    uint64_t epoch = 0;
    std::vector<kova::ui::NodeId> focus_ring;
    kova::ui::NodeId focused = kova::ui::kNoNode;
    std::unordered_map<kova::ui::NodeId, uint32_t> click_counts;
    std::unordered_map<kova::ui::NodeId, std::unique_ptr<kova::ui::OffscreenCanvas>> surfaces;
    std::unordered_map<kova::ui::NodeId, std::vector<std::byte>> tapes;

    kova_ui_host(float w, float h) : window(kova::ui::Viewport{w, h}) {
        window.set_assistive_tech_active(true);
    }
};

namespace {

kova::ui::Rect world_bounds(const kova::ui::LayoutPipeline& layout, kova::ui::NodeId id) {
    kova::ui::Rect rect = layout.node_bounds(id);
    kova::ui::NodeId p = layout.node_parent(id);
    while (p != kova::ui::kNoNode && layout.contains(p)) {
        const auto pb = layout.node_bounds(p);
        rect.x += pb.x;
        rect.y += pb.y;
        p = layout.node_parent(p);
    }
    return rect;
}

kova::ui::CanvasColor to_canvas_color(kova_ui_rgba_c_t c) {
    return {
        static_cast<float>(c.r) / 255.0f,
        static_cast<float>(c.g) / 255.0f,
        static_cast<float>(c.b) / 255.0f,
        static_cast<float>(c.a) / 255.0f,
    };
}

} // namespace

extern "C" {

uint32_t kova_ui_host_abi_version(void) { return KOVA_UI_ABI_VERSION; }

kova_ui_host_t* kova_ui_host_create(float viewport_w, float viewport_h) {
    if (!(viewport_w > 0.0f && viewport_h > 0.0f)) return nullptr;
    try {
        return new kova_ui_host(viewport_w, viewport_h);
    } catch (...) {
        return nullptr;
    }
}

void kova_ui_host_destroy(kova_ui_host_t* host) { delete host; }

uint32_t kova_ui_host_mount_node(kova_ui_host_t* host, uint32_t parent_id,
                                 const kova_ui_node_desc_c_t* desc) {
    if (!host || !desc || desc->primitive > KOVA_UI_PRIM_OVERLAY) return KOVA_UI_NO_NODE;
    try {
        kova::ui::NodeSpec spec;
        spec.primitive = static_cast<kova::ui::PrimitiveKind>(desc->primitive);
        spec.style.display = kova::ui::Display::Flex;
        spec.style.direction = (desc->direction == KOVA_UI_DIR_ROW)
            ? kova::ui::Direction::Row
            : kova::ui::Direction::Column;
        if (desc->width > 0.0f) spec.style.width = desc->width;
        if (desc->height > 0.0f) spec.style.height = desc->height;
        spec.style.flex = desc->flex_grow;
        spec.style.flex_grow = desc->flex_grow;
        spec.style.gap = desc->gap;
        if (desc->padding > 0.0f) spec.style.padding = kova::ui::Edges::all(desc->padding);
        spec.role = static_cast<kova::ui::Role>(desc->role);
        if (desc->name) spec.name = desc->name;
        if (desc->text) spec.text = desc->text;

        const auto id = host->window.create_node(parent_id, std::move(spec));
        host->window.on(id, kova::ui::EventKind::Click, [host, id](kova::ui::SimWindow&, const kova::ui::SimEvent&) {
            host->click_counts[id] += 1;
        });
        if (desc->focusable) {
            host->focus_ring.push_back(id);
            if (host->focused == kova::ui::kNoNode) {
                host->focused = id;
                (void)host->window.focus_input(id);
            }
        }
        return id;
    } catch (...) {
        return KOVA_UI_NO_NODE;
    }
}

bool kova_ui_host_set_text(kova_ui_host_t* host, uint32_t node_id,
                           const char* utf8_text, size_t len) {
    if (!host || !host->window.layout().contains(node_id)) return false;
    if (!utf8_text && len > 0) return false;
    try {
        host->window.set_text(node_id, utf8_text ? std::string_view(utf8_text, len) : std::string_view{});
        return true;
    } catch (...) {
        return false;
    }
}

size_t kova_ui_host_get_text(const kova_ui_host_t* host, uint32_t node_id,
                             char* out_buf, size_t buf_cap) {
    if (!host || !host->window.layout().contains(node_id)) return 0;
    const auto text = host->window.layout().node_text(node_id);
    if (out_buf && buf_cap > 0) {
        const size_t n = std::min(text.size(), buf_cap - 1);
        std::memcpy(out_buf, text.data(), n);
        out_buf[n] = '\0';
    }
    return text.size();
}

uint64_t kova_ui_host_commit(kova_ui_host_t* host) {
    if (!host) return 0;
    (void)host->window.commit();
    return ++host->epoch;
}

bool kova_ui_host_node_bounds(const kova_ui_host_t* host, uint32_t node_id,
                              kova_ui_rect_c_t* out_bounds) {
    if (!host || !out_bounds || !host->window.layout().contains(node_id)) return false;
    const auto r = world_bounds(host->window.layout(), node_id);
    *out_bounds = {r.x, r.y, r.w, r.h};
    return true;
}

uint32_t kova_ui_host_hit_test(const kova_ui_host_t* host, float x, float y) {
    if (!host) return KOVA_UI_NO_NODE;
    return host->window.hit_test(x, y);
}

bool kova_ui_host_focus_node(kova_ui_host_t* host, uint32_t node_id) {
    if (!host || !host->window.layout().contains(node_id)) return false;
    const auto it = std::find(host->focus_ring.begin(), host->focus_ring.end(), node_id);
    if (it == host->focus_ring.end()) return false;
    host->focused = node_id;
    (void)host->window.focus_input(node_id);
    return true;
}

uint32_t kova_ui_host_focused_node(const kova_ui_host_t* host) {
    return host ? host->focused : KOVA_UI_NO_NODE;
}

uint32_t kova_ui_host_tab_step(kova_ui_host_t* host, bool backward) {
    if (!host || host->focus_ring.empty()) return KOVA_UI_NO_NODE;
    const auto it = std::find(host->focus_ring.begin(), host->focus_ring.end(), host->focused);
    size_t idx = (it == host->focus_ring.end())
        ? 0
        : static_cast<size_t>(it - host->focus_ring.begin());
    if (backward) {
        idx = (idx == 0) ? (host->focus_ring.size() - 1) : (idx - 1);
    } else {
        idx = (idx + 1) % host->focus_ring.size();
    }
    host->focused = host->focus_ring[idx];
    (void)host->window.focus_input(host->focused);
    return host->focused;
}

bool kova_ui_host_input_text(kova_ui_host_t* host, uint32_t node_id,
                             const char* utf8_text, size_t len) {
    if (!host || !host->window.layout().contains(node_id)) return false;
    if (!utf8_text && len > 0) return false;
    try {
        host->window.input_text(node_id, utf8_text ? std::string_view(utf8_text, len) : std::string_view{});
        return true;
    } catch (...) {
        return false;
    }
}

bool kova_ui_host_click_at(kova_ui_host_t* host, float x, float y, uint32_t* out_hit_node) {
    if (!host) return false;
    const auto hit = host->window.hit_test(x, y);
    if (out_hit_node) *out_hit_node = hit;
    if (hit == kova::ui::kNoNode) return false;
    if (std::find(host->focus_ring.begin(), host->focus_ring.end(), hit) != host->focus_ring.end()) {
        host->focused = hit;
        (void)host->window.focus_input(hit);
    }
    host->window.click_node(hit);
    return true;
}

uint32_t kova_ui_host_click_count(const kova_ui_host_t* host, uint32_t node_id) {
    if (!host) return 0;
    const auto it = host->click_counts.find(node_id);
    return it == host->click_counts.end() ? 0 : it->second;
}

bool kova_ui_host_paint_drawn_bars(kova_ui_host_t* host, uint32_t canvas_node_id,
                                   kova_ui_rgba_c_t background,
                                   const kova_ui_draw_bar_c_t* bars, size_t bar_count) {
    if (!host || !host->window.layout().contains(canvas_node_id)) return false;
    if (bar_count > 0 && !bars) return false;
    try {
        const auto bounds = host->window.layout().node_bounds(canvas_node_id);
        const int w = std::max(1, static_cast<int>(std::lround(bounds.w)));
        const int h = std::max(1, static_cast<int>(std::lround(bounds.h)));
        auto& surface = host->surfaces[canvas_node_id];
        if (!surface) {
            surface = std::make_unique<kova::ui::OffscreenCanvas>(w, h);
        } else {
            surface->resize(w, h);
        }

        auto& rec = surface->context();
        rec.reset();
        rec.begin_path();
        rec.rect(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h));
        rec.set_fill_color(to_canvas_color(background));
        rec.fill();

        struct BarA11yItem {
            uint64_t id;
            std::string label;
            kova::ui::Rect rect;
        };
        std::vector<BarA11yItem> a11y_items;
        a11y_items.reserve(bar_count);

        for (size_t i = 0; i < bar_count; ++i) {
            const auto& b = bars[i];
            rec.begin_path();
            if (b.radius > 0.0f) {
                rec.rounded_rect(b.rect.x, b.rect.y, b.rect.w, b.rect.h, b.radius);
            } else {
                rec.rect(b.rect.x, b.rect.y, b.rect.w, b.rect.h);
            }
            rec.set_fill_color(to_canvas_color(b.color));
            rec.fill();

            a11y_items.push_back({
                static_cast<uint64_t>(i + 1),
                b.a11y_label ? std::string(b.a11y_label) : ("Bar " + std::to_string(i + 1)),
                kova::ui::Rect{b.rect.x, b.rect.y, b.rect.w, b.rect.h},
            });
        }

        (void)surface->repaint();
        host->tapes[canvas_node_id] = rec.snapshot_tape();

        host->window.set_virtual_accessibility(
            canvas_node_id,
            [items = std::move(a11y_items)]() -> std::vector<kova::ui::VirtualAccessNode> {
                std::vector<kova::ui::VirtualAccessNode> out;
                out.reserve(items.size());
                for (const auto& item : items) {
                    kova::ui::VirtualAccessNode vnode;
                    vnode.stable_key = "bar_" + std::to_string(item.id);
                    vnode.role = kova::ui::Role::Image;
                    vnode.label = item.label;
                    vnode.bounds_in_surface = item.rect;
                    out.push_back(std::move(vnode));
                }
                return out;
            });
        (void)host->window.commit();
        return true;
    } catch (...) {
        return false;
    }
}

bool kova_ui_host_sample_drawn_pixel(const kova_ui_host_t* host, uint32_t canvas_node_id,
                                     int px_x, int px_y, kova_ui_rgba_c_t* out_pixel) {
    if (!host || !out_pixel) return false;
    const auto it = host->surfaces.find(canvas_node_id);
    if (it == host->surfaces.end() || !it->second) return false;
    try {
        const auto px = it->second->raster().pixel_at(px_x, px_y);
        *out_pixel = {px.r, px.g, px.b, px.a};
        return true;
    } catch (...) {
        return false;
    }
}

size_t kova_ui_host_accessibility_json(kova_ui_host_t* host, char* out_buf, size_t buf_cap) {
    if (!host) return 0;
    const auto json = host->window.accessibility_tree_json();
    if (out_buf && buf_cap > 0) {
        const size_t n = std::min(json.size(), buf_cap - 1);
        std::memcpy(out_buf, json.data(), n);
        out_buf[n] = '\0';
    }
    return json.size();
}

} // extern "C"
