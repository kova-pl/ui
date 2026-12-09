#pragma once

#include "kova/ui/canvas.hpp"

#include <cairo.h>

#include <array>
#include <functional>
#include <memory>

namespace kova::ui::canvas_detail {

using Color = std::array<double, 4>;
using Surface = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>;
using Context = std::unique_ptr<cairo_t, decltype(&cairo_destroy)>;
using Path = std::unique_ptr<cairo_path_t, decltype(&cairo_path_destroy)>;

struct Shadow {
    Color color{};
    double x = 0, y = 0, blur = 0;
};

struct Draw {
    bool stroke;
    bool changed;
    Shadow shadow;
    cairo_matrix_t source_transform;
};

// Each observer sees the current path, transform, clip, fill rule, stroke
// width and source. Leave the path and drawing state intact on return.
using DrawObserver = std::function<void(cairo_t*, const Draw&)>;

Context make_context(cairo_surface_t* surface);
void check_status(cairo_status_t status);
bool replay(cairo_t* cr, CanvasFrame frame, AnimSnapshot slots,
            const DrawObserver& draw = {}, const AnimSnapshot* compare = nullptr);
Rect path_bounds(cairo_t* cr, bool stroke);
Rect clip_bounds(cairo_t* cr);
Rect intersect(Rect a, Rect b);
Rect unite(Rect a, Rect b);
double shadow_radius(const Shadow& shadow);
void add_damage_rect(std::vector<Rect>& damage, Rect rect);

} // namespace kova::ui::canvas_detail
