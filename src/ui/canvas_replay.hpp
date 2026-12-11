#pragma once
#include "canvas_replay_probe.hpp"
#if !defined(KOVA_UI_CANVAS_D2D)
#include <cairo.h>
#include <array>
#include <functional>
#include <memory>
#endif
namespace kova::ui::canvas_detail {
#if !defined(KOVA_UI_CANVAS_D2D)
using Color = std::array<double, 4>;
using Surface = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>;
using Context = std::unique_ptr<cairo_t, decltype(&cairo_destroy)>;
using Path = std::unique_ptr<cairo_path_t, decltype(&cairo_path_destroy)>; struct Shadow { Color color{}; double x = 0, y = 0, blur = 0; };
struct Draw { bool stroke; bool changed; Shadow shadow; cairo_matrix_t source_transform; };
using DrawObserver = std::function<void(cairo_t*, const Draw&)>; Context make_context(cairo_surface_t* surface);
void check_status(cairo_status_t status); bool replay(cairo_t* cr, CanvasFrame frame, AnimSnapshot slots,
const DrawObserver& draw = {}, const AnimSnapshot* compare = nullptr); Rect path_bounds(cairo_t* cr, bool stroke);
Rect clip_bounds(cairo_t* cr); Rect intersect(Rect a, Rect b); Rect unite(Rect a, Rect b); double shadow_radius(const Shadow& shadow);
void add_damage_rect(std::vector<Rect>& damage, Rect rect);
#endif
}
