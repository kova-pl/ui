#include "canvas_replay.hpp"

#include <pango/pangocairo.h>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace kova::ui {
namespace canvas_detail {
namespace {

constexpr auto pi = std::numbers::pi;

float resolve(uint32_t id, AnimSnapshot slots) {
    if (id == 0 || id > slots.size()) throw std::out_of_range("canvas animation slot");
    const float value = slots[id - 1];
    if (!std::isfinite(value)) throw std::invalid_argument("non-finite animation value");
    return value;
}

struct PaintStyle {
    Color color{0, 0, 0, 1};
    std::shared_ptr<cairo_pattern_t> gradient;
    cairo_matrix_t gradient_transform{};
    bool changed = false;
};

struct State {
    PaintStyle fill, stroke;
    Shadow shadow;
    cairo_matrix_t transform;
    bool transform_valid = true;
    bool transform_changed = false, clip_changed = false, width_changed = false, shadow_changed = false;
};

Color color(const double* values) {
    return {std::clamp(values[0], 0., 1.), std::clamp(values[1], 0., 1.),
            std::clamp(values[2], 0., 1.), std::clamp(values[3], 0., 1.)};
}

cairo_matrix_t set_source(cairo_t* cr, const PaintStyle& paint) {
    cairo_matrix_t matrix;
    cairo_get_matrix(cr, &matrix);
    if (!paint.gradient) {
        const auto& c = paint.color;
        cairo_set_source_rgba(cr, c[0], c[1], c[2], c[3]);
        return matrix;
    }
    cairo_set_matrix(cr, &paint.gradient_transform);
    cairo_set_source(cr, paint.gradient.get());
    cairo_set_matrix(cr, &matrix);
    return paint.gradient_transform;
}

cairo_fill_rule_t fill_rule(bool even_odd) {
    return even_odd ? CAIRO_FILL_RULE_EVEN_ODD : CAIRO_FILL_RULE_WINDING;
}

uint64_t hash_bitmap_bytes(CanvasFrame payload) noexcept {
    uint64_t h = 14695981039346656037ull ^ payload.size();
    const auto* p = reinterpret_cast<const uint8_t*>(payload.data());
    const size_t n = payload.size();
    const size_t step = n > 4096 ? (n / 256) & ~size_t{7} : 8;
    for (size_t i = 0; i + 8 <= n; i += step ? step : 8) {
        uint64_t word = 0;
        std::memcpy(&word, p + i, sizeof(word));
        h = (h ^ word) * 1099511628211ull;
    }
    return h;
}

Surface bitmap_surface(const CanvasCommand& cmd) {
    struct CachedBitmap {
        uint32_t width = 0, height = 0;
        uint64_t hash = 0;
        std::vector<std::byte> raw;
        Surface surface{nullptr, cairo_surface_destroy};
    };
    thread_local CachedBitmap cache;
    const uint64_t h = hash_bitmap_bytes(cmd.payload);
    if (cache.surface && cache.width == cmd.bitmap_width && cache.height == cmd.bitmap_height &&
        cache.hash == h && cache.raw.size() == cmd.payload.size() &&
        std::memcmp(cache.raw.data(), cmd.payload.data(), cmd.payload.size()) == 0) {
        return Surface(cairo_surface_reference(cache.surface.get()), cairo_surface_destroy);
    }

    Surface surface(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cmd.bitmap_width, cmd.bitmap_height),
                    cairo_surface_destroy);
    check_status(cairo_surface_status(surface.get()));
    auto* pixels = cairo_image_surface_get_data(surface.get());
    const auto stride = cairo_image_surface_get_stride(surface.get());
    const auto* src_bytes = reinterpret_cast<const uint8_t*>(cmd.payload.data());
    for (uint32_t y = 0; y < cmd.bitmap_height; ++y) {
        const uint8_t* row_in = src_bytes + size_t{y} * cmd.bitmap_width * 4;
        auto* row_out = reinterpret_cast<uint32_t*>(pixels + y * size_t(stride));
        for (uint32_t x = 0; x < cmd.bitmap_width; ++x) {
            const uint8_t* px = row_in + size_t{x} * 4;
            const uint32_t alpha = px[3];
            if (alpha == 255u) {
                row_out[x] = 0xff000000u | (uint32_t{px[0]} << 16) | (uint32_t{px[1]} << 8) | uint32_t{px[2]};
            } else if (alpha == 0u) {
                row_out[x] = 0u;
            } else {
                const uint32_t r = (uint32_t{px[0]} * alpha + 127u) / 255u;
                const uint32_t g = (uint32_t{px[1]} * alpha + 127u) / 255u;
                const uint32_t b = (uint32_t{px[2]} * alpha + 127u) / 255u;
                row_out[x] = (alpha << 24) | (r << 16) | (g << 8) | b;
            }
        }
    }
    cairo_surface_mark_dirty(surface.get());
    if (cmd.payload.size() <= 1024 * 1024) {
        cache.width = cmd.bitmap_width;
        cache.height = cmd.bitmap_height;
        cache.hash = h;
        cache.raw.assign(cmd.payload.begin(), cmd.payload.end());
        cache.surface.reset(cairo_surface_reference(surface.get()));
    }
    return surface;
}

struct Point {
    double x = 0, y = 0;
};

struct PathCursor {
    Point current, subpath;
    bool has_current = false, has_subpath = false;
};

Point to_device(cairo_t* cr, double x, double y) {
    cairo_matrix_t matrix;
    cairo_get_matrix(cr, &matrix);
    cairo_matrix_transform_point(&matrix, &x, &y);
    return {x, y};
}

void track_current(cairo_t* cr, PathCursor& cursor, double x, double y) {
    cursor.current = to_device(cr, x, y);
    cursor.has_current = true;
}

void track_move(cairo_t* cr, PathCursor& cursor, double x, double y) {
    track_current(cr, cursor, x, y);
    cursor.subpath = cursor.current;
    cursor.has_subpath = true;
}

bool current_user(cairo_t* cr, const PathCursor& cursor, double& x, double& y) {
    if (cursor.has_current) {
        x = cursor.current.x;
        y = cursor.current.y;
        cairo_device_to_user(cr, &x, &y);
        return true;
    }
    if (!cairo_has_current_point(cr)) return false;
    cairo_get_current_point(cr, &x, &y);
    return true;
}

void arc_to(cairo_t* cr, PathCursor& cursor, double x1, double y1, double x2, double y2,
            double radius) {
    double x0, y0;
    if (!current_user(cr, cursor, x0, y0)) {
        cairo_move_to(cr, x1, y1);
        track_move(cr, cursor, x1, y1);
        return;
    }
    double ux = x0 - x1, uy = y0 - y1, vx = x2 - x1, vy = y2 - y1;
    const double ulen = std::hypot(ux, uy), vlen = std::hypot(vx, vy);
    if (ulen == 0 || vlen == 0 || radius <= 0) {
        cairo_line_to(cr, x1, y1);
        track_current(cr, cursor, x1, y1);
        return;
    }
    ux /= ulen;
    uy /= ulen;
    vx /= vlen;
    vy /= vlen;
    const double cross = ux * vy - uy * vx;
    if (std::abs(cross) < 1e-12) {
        cairo_line_to(cr, x1, y1);
        track_current(cr, cursor, x1, y1);
        return;
    }
    const double distance = radius * (1 + ux * vx + uy * vy) / std::abs(cross);
    const double direction = std::copysign(1., cross);
    const double cx = x1 + ux * distance - direction * uy * radius;
    const double cy = y1 + uy * distance + direction * ux * radius;
    const double start = std::atan2(-direction * ux, direction * uy);
    const double end = std::atan2(direction * vx, -direction * vy);
    if (cross < 0) cairo_arc(cr, cx, cy, radius, start, end);
    else cairo_arc_negative(cr, cx, cy, radius, start, end);
    track_current(cr, cursor, cx + radius * std::cos(end), cy + radius * std::sin(end));
}

void ellipse_to(cairo_t* cr, PathCursor& cursor, double x1, double y1, double rx, double ry,
                double rotation, bool large, bool sweep, double x2, double y2) {
    if (x1 == x2 && y1 == y2) return;
    if (rx == 0 || ry == 0) {
        cairo_line_to(cr, x2, y2);
        track_current(cr, cursor, x2, y2);
        return;
    }

    // Solve SVG's endpoint parameterization in the unit ellipse.
    const double cosine = std::cos(rotation), sine = std::sin(rotation);
    const double dx = (x1 - x2) * .5, dy = (y1 - y2) * .5;
    double x = (cosine * dx + sine * dy) / rx;
    double y = (-sine * dx + cosine * dy) / ry;
    double length = std::hypot(x, y);
    if (length == 0) {
        track_current(cr, cursor, x2, y2);
        return;
    }
    if (length > 1) {
        rx *= length;
        ry *= length;
        x /= length;
        y /= length;
        length = 1;
    }
    const double direction = large == sweep ? -1. : 1.;
    const double factor = direction * std::sqrt(std::max(0., 1 - length * length));
    const double u = factor * (y / length), v = -factor * (x / length);
    const double cx = cosine * rx * u - sine * ry * v + (x1 + x2) * .5;
    const double cy = sine * rx * u + cosine * ry * v + (y1 + y2) * .5;
    const double start = std::atan2(y - v, x - u);
    const double end = std::atan2(-y - v, -x - u);
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_rotate(cr, rotation);
    cairo_scale(cr, rx, ry);
    if (sweep) cairo_arc(cr, 0, 0, 1, start, end);
    else cairo_arc_negative(cr, 0, 0, 1, start, end);
    cairo_restore(cr);
    track_current(cr, cursor, x2, y2);
}

Point rounded_rect(cairo_t* cr, double x, double y, double w, double h, double r) {
    r = std::clamp(r, 0., std::min(std::abs(w), std::abs(h)) * .5);
    if (r == 0) {
        cairo_rectangle(cr, x, y, w, h);
        return {x, y};
    }
    const auto sx = std::copysign(1., w);
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, sx, std::copysign(1., h));
    w = std::abs(w);
    h = std::abs(h);
    cairo_new_sub_path(cr);
    cairo_arc(cr, w - r, r, r, -pi / 2, 0);
    cairo_arc(cr, w - r, h - r, r, 0, pi / 2);
    cairo_arc(cr, r, h - r, r, pi / 2, pi);
    cairo_arc(cr, r, r, r, pi, 3 * pi / 2);
    cairo_close_path(cr);
    cairo_restore(cr);
    return {x + sx * (w - r), y};
}

using Layout = std::unique_ptr<PangoLayout, decltype(&g_object_unref)>;

Layout text_layout(cairo_t* cr, std::string_view text, std::string_view family, double size,
                   bool tabular_nums) {
    if (text.size() > std::numeric_limits<int>::max()) throw std::length_error("canvas text is too long");
    // Shape in canvas units so measuring and drawing agree under transforms.
    cairo_save(cr);
    cairo_identity_matrix(cr);
    Layout layout(pango_cairo_create_layout(cr), g_object_unref);
    cairo_restore(cr);
    auto* description = pango_font_description_new();
    const std::string name(family);
    pango_font_description_set_family(description, name.empty() ? "sans-serif" : name.c_str());
    pango_font_description_set_absolute_size(description, size * PANGO_SCALE);
    pango_layout_set_font_description(layout.get(), description);
    pango_font_description_free(description);
    pango_context_set_round_glyph_positions(pango_layout_get_context(layout.get()), false);
    pango_layout_set_single_paragraph_mode(layout.get(), true);
    pango_layout_set_text(layout.get(), text.empty() ? "" : text.data(), static_cast<int>(text.size()));
    if (tabular_nums) {
        auto* attrs = pango_attr_list_new();
        pango_attr_list_insert(attrs, pango_attr_font_features_new("tnum=1"));
        pango_layout_set_attributes(layout.get(), attrs);
        pango_attr_list_unref(attrs);
    }
    return layout;
}

double text_width_and_path(PangoLayout* layout, std::string_view text, bool tabular,
                           cairo_t* path = nullptr, double x = 0, double y = 0) {
    int width = 0;
    pango_layout_get_size(layout, &width, nullptr);
    if (!tabular) {
        if (path) {
            cairo_move_to(path, x, y);
            pango_cairo_layout_path(path, layout);
        }
        return double(width) / PANGO_SCALE;
    }

    // Some fonts have proportional digits and no tnum feature. Center those
    // glyphs in cells using the widest digit advance in each resolved font.
    using Glyphs = std::unique_ptr<PangoGlyphString, decltype(&pango_glyph_string_free)>;
    using Iter = std::unique_ptr<PangoLayoutIter, decltype(&pango_layout_iter_free)>;
    const Iter iter(pango_layout_get_iter(layout), pango_layout_iter_free);
    std::vector<std::pair<PangoFont*, int>> digit_widths;
    double extra = 0;
    do {
        const auto* run = pango_layout_iter_get_run_readonly(iter.get());
        if (!run) continue;
        const auto& analysis = run->item->analysis;
        Glyphs glyphs(nullptr, pango_glyph_string_free);
        int digit_width = -1;
        double run_extra = 0;
        for (int i = 0; i < run->glyphs->num_glyphs; ++i) {
            const auto& glyph = run->glyphs->glyphs[i];
            const size_t offset = size_t(run->item->offset) + run->glyphs->log_clusters[i];
            if (!glyph.attr.is_cluster_start || offset >= text.size() ||
                text[offset] < '0' || text[offset] > '9') continue;
            if (digit_width < 0) {
                const auto cached = std::ranges::find(digit_widths, analysis.font,
                                                      &std::pair<PangoFont*, int>::first);
                if (cached != digit_widths.end()) {
                    digit_width = cached->second;
                } else {
                    const Glyphs sample(pango_glyph_string_new(), pango_glyph_string_free);
                    digit_width = 0;
                    for (char digit = '0'; digit <= '9'; ++digit) {
                        pango_shape(&digit, 1, &analysis, sample.get());
                        digit_width = std::max(digit_width, pango_glyph_string_get_width(sample.get()));
                    }
                    digit_widths.emplace_back(analysis.font, digit_width);
                }
            }
            const int padding = digit_width - glyph.geometry.width;
            run_extra += padding;
            if (path && padding != 0) {
                if (!glyphs) glyphs.reset(pango_glyph_string_copy(run->glyphs));
                glyphs->glyphs[i].geometry.width += padding;
                glyphs->glyphs[i].geometry.x_offset += padding / 2;
            }
        }
        if (path) {
            PangoRectangle logical;
            pango_layout_iter_get_run_extents(iter.get(), nullptr, &logical);
            cairo_move_to(path, x + (logical.x + extra) / PANGO_SCALE,
                          y + double(pango_layout_iter_get_baseline(iter.get())) / PANGO_SCALE);
            pango_cairo_glyph_string_path(path, analysis.font, glyphs ? glyphs.get() : run->glyphs);
        }
        extra += run_extra;
    } while (pango_layout_iter_next_run(iter.get()));
    return (width + extra) / PANGO_SCALE;
}

void multiply(cairo_t* cr, State& state, const cairo_matrix_t& adjustment, bool changed) {
    // Cairo's multiply takes the matrices in application order.
    cairo_matrix_multiply(&state.transform, &adjustment, &state.transform);
    cairo_matrix_t inverse = state.transform;
    state.transform_valid = cairo_matrix_invert(&inverse) == CAIRO_STATUS_SUCCESS &&
        std::isfinite(inverse.xx) && std::isfinite(inverse.xy) && std::isfinite(inverse.yx) &&
        std::isfinite(inverse.yy) && std::isfinite(inverse.x0) && std::isfinite(inverse.y0);
    if (state.transform_valid) cairo_set_matrix(cr, &state.transform);
    else cairo_identity_matrix(cr);
    state.transform_changed |= changed;
}

Rect bounds(double x0, double y0, double x1, double y1) {
    return {static_cast<float>(x0), static_cast<float>(y0),
            static_cast<float>(std::max(0., x1 - x0)), static_cast<float>(std::max(0., y1 - y0))};
}

} // namespace

Context make_context(cairo_surface_t* surface) {
    Surface recording(nullptr, cairo_surface_destroy);
    if (!surface) {
        recording.reset(cairo_recording_surface_create(CAIRO_CONTENT_COLOR_ALPHA, nullptr));
        surface = recording.get();
    }
    Context cr(cairo_create(surface), cairo_destroy);
    check_status(cairo_status(cr.get()));
    cairo_set_tolerance(cr.get(), .01);
    return cr;
}

void check_status(cairo_status_t status) {
    if (status != CAIRO_STATUS_SUCCESS) throw std::runtime_error(cairo_status_to_string(status));
}

bool replay(cairo_t* cr, CanvasFrame frame, AnimSnapshot slots,
            const DrawObserver& draw, const AnimSnapshot* compare) {
    State state;
    PathCursor path;
    cairo_get_matrix(cr, &state.transform);
    cairo_set_line_width(cr, 1);
    std::vector<State> stack;
    struct Mask {
        State saved;
        PaintStyle paint;
        size_t save_depth;
        bool grouped;
    };
    std::vector<Mask> masks;
    bool path_changed = false;
    PaintStyle* gradient = nullptr;
    CanvasCommandReader reader(frame);

    while (!reader.done()) {
        const auto cmd = reader.next();
        const auto& op = cmd.op;
        std::array<double, 7> v{};
        bool changed = false;
        for (unsigned i = 0; i < op.operand_count; ++i) {
            const auto word = cmd.words[i];
            if (op.animated_operands & (1u << i)) {
                v[i] = resolve(word, slots);
                if (compare) changed |= v[i] != resolve(word, *compare);
            } else {
                v[i] = std::bit_cast<float>(word);
            }
        }

        const bool mask_changed = compare && std::ranges::any_of(masks, [](const auto& mask) {
            return mask.paint.changed;
        });
        if (op.opcode != CanvasOpcode::ColorStop) gradient = nullptr;
        if (op.opcode >= CanvasOpcode::MoveTo && op.opcode <= CanvasOpcode::ClosePath) {
            path_changed |= changed || state.transform_changed;
            if (!state.transform_valid && op.opcode != CanvasOpcode::ClosePath) continue;
        }
        cairo_matrix_t adjustment;
        switch (op.opcode) {
        case CanvasOpcode::BeginPath:
            cairo_new_path(cr);
            path = {};
            path_changed = false;
            break;
        case CanvasOpcode::MoveTo:
            cairo_move_to(cr, v[0], v[1]);
            track_move(cr, path, v[0], v[1]);
            break;
        case CanvasOpcode::LineTo:
            cairo_line_to(cr, v[0], v[1]);
            if (cairo_has_current_point(cr)) track_current(cr, path, v[0], v[1]);
            break;
        case CanvasOpcode::QuadTo: {
            if (!cairo_has_current_point(cr)) {
                cairo_move_to(cr, v[0], v[1]);
                track_move(cr, path, v[0], v[1]);
            }
            double x, y;
            cairo_get_current_point(cr, &x, &y);
            cairo_curve_to(cr, x + (v[0] - x) * (2. / 3), y + (v[1] - y) * (2. / 3),
                           v[2] + (v[0] - v[2]) * (2. / 3), v[3] + (v[1] - v[3]) * (2. / 3),
                           v[2], v[3]);
            track_current(cr, path, v[2], v[3]);
            break;
        }
        case CanvasOpcode::CubicTo:
            if (!cairo_has_current_point(cr)) track_move(cr, path, v[0], v[1]);
            cairo_curve_to(cr, v[0], v[1], v[2], v[3], v[4], v[5]);
            track_current(cr, path, v[4], v[5]);
            break;
        case CanvasOpcode::ArcTo:
            arc_to(cr, path, v[0], v[1], v[2], v[3], v[4]);
            break;
        case CanvasOpcode::EllipseTo: {
            double x1, y1;
            if (!current_user(cr, path, x1, y1)) {
                cairo_get_current_point(cr, &x1, &y1);
            }
            ellipse_to(cr, path, x1, y1, std::abs(v[0]), std::abs(v[1]), v[2], v[3] != 0,
                       v[4] != 0, v[5], v[6]);
            break;
        }
        case CanvasOpcode::Rect:
            cairo_rectangle(cr, v[0], v[1], v[2], v[3]);
            track_move(cr, path, v[0], v[1]);
            break;
        case CanvasOpcode::RoundedRect: {
            const auto current = rounded_rect(cr, v[0], v[1], v[2], v[3], v[4]);
            track_move(cr, path, current.x, current.y);
            break;
        }
        case CanvasOpcode::ClosePath:
            cairo_close_path(cr);
            if (path.has_subpath) {
                path.current = path.subpath;
                path.has_current = true;
            } else if (cairo_has_current_point(cr)) {
                double x, y;
                cairo_get_current_point(cr, &x, &y);
                track_move(cr, path, x, y);
            }
            break;
        case CanvasOpcode::Save:
            stack.push_back(state);
            cairo_save(cr);
            break;
        case CanvasOpcode::Restore:
            if (!masks.empty() && masks.back().save_depth == stack.size())
                throw std::invalid_argument("canvas restore crosses a mask");
            if (!stack.empty()) {
                state = std::move(stack.back());
                stack.pop_back();
                cairo_restore(cr);
            }
            break;
        case CanvasOpcode::Translate:
            cairo_matrix_init_translate(&adjustment, v[0], v[1]);
            multiply(cr, state, adjustment, changed);
            break;
        case CanvasOpcode::Rotate:
            cairo_matrix_init_rotate(&adjustment, v[0]);
            multiply(cr, state, adjustment, changed);
            break;
        case CanvasOpcode::Scale:
            cairo_matrix_init_scale(&adjustment, v[0], v[1]);
            multiply(cr, state, adjustment, changed);
            break;
        case CanvasOpcode::Transform:
            cairo_matrix_init(&adjustment, v[0], v[1], v[2], v[3], v[4], v[5]);
            multiply(cr, state, adjustment, changed);
            break;
        case CanvasOpcode::FillColor:
        case CanvasOpcode::StrokeColor: {
            auto& style = op.opcode == CanvasOpcode::FillColor ? state.fill : state.stroke;
            style = PaintStyle{color(v.data()), {}, {}, changed};
            break;
        }
        case CanvasOpcode::StrokeWidth:
            // A nonpositive width disables the stroke for this state.
            cairo_set_line_width(cr, std::max(0., v[0]));
            state.width_changed = changed;
            break;
        case CanvasOpcode::LinearGradient:
        case CanvasOpcode::RadialGradient: {
            gradient = v[0] == 0 ? &state.fill : &state.stroke;
            if (!compare) {
                auto* pattern = op.opcode == CanvasOpcode::LinearGradient
                    ? cairo_pattern_create_linear(v[1], v[2], v[3], v[4])
                    : cairo_pattern_create_radial(v[1], v[2], std::max(0., v[3]), v[4], v[5], std::max(0., v[6]));
                gradient->gradient = {pattern, cairo_pattern_destroy};
                check_status(cairo_pattern_status(pattern));
                cairo_pattern_set_extend(pattern, CAIRO_EXTEND_PAD);
                cairo_get_matrix(cr, &gradient->gradient_transform);
            } else {
                gradient->gradient.reset();
            }
            gradient->changed = changed || state.transform_changed;
            break;
        }
        case CanvasOpcode::ColorStop: {
            if (!gradient) throw std::invalid_argument("canvas color stop without a gradient");
            if (!compare) {
                const auto c = color(v.data() + 1);
                cairo_pattern_add_color_stop_rgba(gradient->gradient.get(), std::clamp(v[0], 0., 1.),
                                                 c[0], c[1], c[2], c[3]);
                check_status(cairo_pattern_status(gradient->gradient.get()));
            }
            gradient->changed |= changed;
            break;
        }
        case CanvasOpcode::Shadow:
            state.shadow = {color(v.data()), v[4], v[5], std::max(0., v[6])};
            state.shadow_changed = changed;
            break;
        case CanvasOpcode::Clip:
            cairo_set_fill_rule(cr, fill_rule(v[0] != 0));
            cairo_clip_preserve(cr);
            state.clip_changed |= path_changed || changed;
            break;
        case CanvasOpcode::Fill:
            if (draw) {
                const bool affected = mask_changed || changed || path_changed || state.clip_changed ||
                                      state.fill.changed || state.shadow_changed;
                if (!compare || affected) {
                    cairo_set_fill_rule(cr, fill_rule(v[0] != 0));
                    draw(cr, {false, affected, state.shadow,
                              compare ? cairo_matrix_t{} : set_source(cr, state.fill)});
                }
            }
            break;
        case CanvasOpcode::Stroke:
            if (draw && state.transform_valid && cairo_get_line_width(cr) > 0) {
                const bool affected = mask_changed || path_changed || state.transform_changed ||
                                      state.clip_changed || state.width_changed || state.stroke.changed ||
                                      state.shadow_changed;
                if (!compare || affected) {
                    draw(cr, {true, affected, state.shadow,
                              compare ? cairo_matrix_t{} : set_source(cr, state.stroke)});
                }
            }
            break;
        case CanvasOpcode::DrawText: {
            const auto text = cmd.text;
            const auto family = cmd.family;
            const bool affected = mask_changed || changed || state.transform_changed || state.clip_changed ||
                                  state.fill.changed || state.shadow_changed;
            if (!draw || !state.transform_valid || v[2] <= 0 || text.empty() || (compare && !affected))
                break;
            const auto layout = text_layout(cr, text, family, v[2], v[3] != 0);
            const Path path(cairo_copy_path(cr), cairo_path_destroy);
            check_status(path->status);
            cairo_new_path(cr);
            text_width_and_path(layout.get(), text, v[3] != 0, cr, v[0],
                                v[1] - double(pango_layout_get_baseline(layout.get())) / PANGO_SCALE);
            cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
            draw(cr, {false, affected, state.shadow, set_source(cr, state.fill)});
            cairo_new_path(cr);
            cairo_append_path(cr, path.get());
            break;
        }
        case CanvasOpcode::ParagraphGeometry:
            break;
        case CanvasOpcode::DrawParagraphColors:
        case CanvasOpcode::DrawBitmap: {
            const bool is_bitmap = op.opcode == CanvasOpcode::DrawBitmap;
            const auto fill = is_bitmap || v[2] != 0
                ? PaintStyle{color(v.data() + 3), {}, {}, changed} : state.fill;
            const bool affected = mask_changed || changed || state.transform_changed || state.clip_changed ||
                                  fill.changed || state.shadow_changed;
            if (!draw || !state.transform_valid || (compare && !affected) || (is_bitmap && (v[2] <= 0 || v[3] <= 0)))
                break;
            const Path saved(cairo_copy_path(cr), cairo_path_destroy);
            check_status(saved->status);
            cairo_save(cr);
            cairo_new_path(cr);
            auto source = set_source(cr, fill);
            if (is_bitmap) {
                cairo_rectangle(cr, v[0], v[1], v[2], v[3]);
                if (!compare) {
                    const auto surface = bitmap_surface(cmd);
                    cairo_translate(cr, v[0], v[1]);
                    cairo_scale(cr, v[2] / cmd.bitmap_width, v[3] / cmd.bitmap_height);
                    cairo_get_matrix(cr, &source);
                    cairo_set_source_surface(cr, surface.get(), 0, 0);
                    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
                    cairo_set_matrix(cr, &state.transform);
                }
            } else {
                // Translate the complete positioned outline in one CTM.
                cairo_translate(cr, v[0], v[1]);
                visit_outline(cmd.payload, [&](uint8_t verb, const auto& p) {
                    switch (verb) {
                    case 0: cairo_move_to(cr, p[0], p[1]); break;
                    case 1: cairo_line_to(cr, p[0], p[1]); break;
                    case 2: cairo_curve_to(cr, p[0], p[1], p[2], p[3], p[4], p[5]); break;
                    case 3: cairo_close_path(cr); break;
                    }
                });
                cairo_set_matrix(cr, &state.transform);
            }
            cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
            draw(cr, {false, affected, state.shadow, source});
            cairo_restore(cr);
            cairo_new_path(cr);
            cairo_append_path(cr, saved.get());
            break;
        }
        case CanvasOpcode::PushLinearGradientMask: {
            if (masks.size() == CanvasTape::max_mask_depth)
                throw std::invalid_argument("canvas mask stack too deep");
            // A singular transform still permits fills of the existing path.
            masks.push_back({state, {}, stack.size(), bool(draw) && !compare});
            auto& mask = masks.back();
            if (mask.grouped) {
                cairo_push_group(cr);
                cairo_reset_clip(cr);
            } else {
                cairo_save(cr);
            }
            gradient = &mask.paint;
            if (!compare) {
                auto* pattern = cairo_pattern_create_linear(v[0], v[1], v[2], v[3]);
                gradient->gradient = {pattern, cairo_pattern_destroy};
                check_status(cairo_pattern_status(pattern));
                cairo_pattern_set_extend(pattern, CAIRO_EXTEND_PAD);
            }
            gradient->changed = changed || state.transform_changed;
            break;
        }
        case CanvasOpcode::PopMask: {
            if (masks.empty() || masks.back().save_depth != stack.size())
                throw std::invalid_argument("unbalanced canvas mask");
            auto mask = std::move(masks.back());
            masks.pop_back();
            state = std::move(mask.saved);
            if (mask.grouped) {
                const std::unique_ptr<cairo_pattern_t, decltype(&cairo_pattern_destroy)> group(
                    cairo_pop_group(cr), cairo_pattern_destroy);
                check_status(cairo_pattern_status(group.get()));
                if (state.transform_valid) {
                    cairo_save(cr);
                    cairo_set_source(cr, group.get());
                    cairo_mask(cr, mask.paint.gradient.get());
                    cairo_restore(cr);
                }
            } else {
                cairo_restore(cr);
            }
            break;
        }
        }
    }
    if (!masks.empty()) throw std::invalid_argument("unclosed canvas mask");
    check_status(cairo_status(cr));
    return state.transform_valid;
}

Rect path_bounds(cairo_t* cr, bool stroke) {
    double x0, y0, x1, y1;
    if (!stroke) {
        cairo_save(cr);
        cairo_identity_matrix(cr);
        cairo_fill_extents(cr, &x0, &y0, &x1, &y1);
        cairo_restore(cr);
        return bounds(x0, y0, x1, y1);
    }

    cairo_stroke_extents(cr, &x0, &y0, &x1, &y1);
    if (x0 >= x1 || y0 >= y1) return {};
    std::array x{x0, x1, x0, x1};
    std::array y{y0, y0, y1, y1};
    for (size_t i = 0; i < x.size(); ++i) cairo_user_to_device(cr, &x[i], &y[i]);
    return bounds(*std::min_element(x.begin(), x.end()), *std::min_element(y.begin(), y.end()),
                  *std::max_element(x.begin(), x.end()), *std::max_element(y.begin(), y.end()));
}

Rect clip_bounds(cairo_t* cr) {
    cairo_save(cr);
    cairo_identity_matrix(cr);
    double x0, y0, x1, y1;
    cairo_clip_extents(cr, &x0, &y0, &x1, &y1);
    cairo_restore(cr);
    return bounds(x0, y0, x1, y1);
}

Rect intersect(Rect a, Rect b) {
    return bounds(std::max(a.x, b.x), std::max(a.y, b.y),
                  std::min(double(a.x) + a.w, double(b.x) + b.w),
                  std::min(double(a.y) + a.h, double(b.y) + b.h));
}

Rect unite(Rect a, Rect b) {
    return bounds(std::min(a.x, b.x), std::min(a.y, b.y),
                  std::max(double(a.x) + a.w, double(b.x) + b.w),
                  std::max(double(a.y) + a.h, double(b.y) + b.h));
}

double shadow_radius(const Shadow& shadow) { return std::ceil(shadow.blur); }

void add_damage_rect(std::vector<Rect>& damage, Rect rect) {
    if (rect.w <= 0 || rect.h <= 0) return;
    bool merged = true;
    while (merged) {
        merged = false;
        for (size_t i = 0; i < damage.size();) {
            const auto overlap = intersect(rect, damage[i]);
            if (overlap.w > 0 && overlap.h > 0) {
                rect = unite(rect, damage[i]);
                damage[i] = damage.back();
                damage.pop_back();
                merged = true;
            } else {
                ++i;
            }
        }
    }
    damage.push_back(rect);
}

namespace {

struct AnalyticalState {
    cairo_matrix_t transform{1, 0, 0, 1, 0, 0};
    Rect clip{};
    Shadow shadow{};
    double line_width = 1.0;
    bool transform_valid = true;
    bool transform_changed = false;
    bool clip_changed = false;
    bool fill_changed = false;
    bool stroke_changed = false;
    bool width_changed = false;
    bool shadow_changed = false;
};

Rect transform_rect_aabb(const cairo_matrix_t& m, double x, double y, double w, double h) noexcept;

struct AnalyticalPath {
    bool empty = true;
    bool has_bounds = false;
    bool deferred_local = false;
    bool axis_aligned_rect = false;
    double lx = 0, ly = 0, lw = 0, lh = 0;
    cairo_matrix_t deferred_m{};
    Rect bounds_box{};

    void clear() noexcept {
        empty = true;
        has_bounds = false;
        deferred_local = false;
        axis_aligned_rect = false;
    }
    Rect materialize() noexcept {
        if (deferred_local) {
            bounds_box = (deferred_m.xy == 0.0 && deferred_m.yx == 0.0)
                ? bounds(std::min(deferred_m.xx * lx + deferred_m.x0, deferred_m.xx * (lx + lw) + deferred_m.x0),
                         std::min(deferred_m.yy * ly + deferred_m.y0, deferred_m.yy * (ly + lh) + deferred_m.y0),
                         std::max(deferred_m.xx * lx + deferred_m.x0, deferred_m.xx * (lx + lw) + deferred_m.x0),
                         std::max(deferred_m.yy * ly + deferred_m.y0, deferred_m.yy * (ly + lh) + deferred_m.y0))
                : transform_rect_aabb(deferred_m, lx, ly, lw, lh);
            deferred_local = false;
        }
        return bounds_box;
    }
    void add_local_rect(const cairo_matrix_t& m, double x, double y, double w, double h, bool axis_rect) noexcept {
        if (empty) {
            empty = false;
            has_bounds = true;
            deferred_local = true;
            axis_aligned_rect = axis_rect;
            lx = x; ly = y; lw = w; lh = h;
            deferred_m = m;
        } else {
            (void)materialize();
            axis_aligned_rect = false;
            const Rect box = transform_rect_aabb(m, x, y, w, h);
            if (box.w > 0 && box.h > 0) {
                bounds_box = bounds_box.w > 0 && bounds_box.h > 0 ? unite(bounds_box, box) : box;
            }
        }
    }
};

void apply_matrix(AnalyticalState& st, const cairo_matrix_t& adj, bool changed) noexcept {
    cairo_matrix_multiply(&st.transform, &adj, &st.transform);
    cairo_matrix_t inv = st.transform;
    st.transform_valid = cairo_matrix_invert(&inv) == CAIRO_STATUS_SUCCESS &&
        std::isfinite(inv.xx) && std::isfinite(inv.xy) && std::isfinite(inv.yx) &&
        std::isfinite(inv.yy) && std::isfinite(inv.x0) && std::isfinite(inv.y0);
    st.transform_changed |= changed;
}

Rect transform_rect_aabb(const cairo_matrix_t& m, double x, double y, double w, double h) noexcept {
    if (w == 0.0 || h == 0.0) return {};
    std::array<double, 4> xs{x, x + w, x, x + w};
    std::array<double, 4> ys{y, y, y + h, y + h};
    for (size_t i = 0; i < 4; ++i) cairo_matrix_transform_point(&m, &xs[i], &ys[i]);
    const auto [min_x, max_x] = std::minmax_element(xs.begin(), xs.end());
    const auto [min_y, max_y] = std::minmax_element(ys.begin(), ys.end());
    return bounds(*min_x, *min_y, *max_x, *max_y);
}

void emit_analytical_damage(std::vector<Rect>& damage, Rect viewport, const AnalyticalState& st, Rect area) {
    if (area.w <= 0 || area.h <= 0) return;
    const Rect clip = intersect(viewport, st.clip);
    if (clip.w <= 0 || clip.h <= 0) return;
    const auto push_padded = [&](double left, double top, double right, double bottom) {
        const Rect r = intersect(clip, bounds(std::floor(left - 1), std::floor(top - 1),
                                              std::ceil(right + 1), std::ceil(bottom + 1)));
        add_damage_rect(damage, r);
    };
    const double right = double(area.x) + area.w;
    const double bottom = double(area.y) + area.h;
    push_padded(area.x, area.y, right, bottom);
    if (st.shadow.color[3] > 0) {
        const double r = shadow_radius(st.shadow);
        push_padded(area.x + st.shadow.x - r, area.y + st.shadow.y - r,
                    right + st.shadow.x + r, bottom + st.shadow.y + r);
    }
}

bool try_compute_analytical_damage(CanvasFrame frame, AnimSnapshot before, AnimSnapshot after,
                                   Rect viewport, std::vector<Rect>& out_damage) {
    AnalyticalState s0{.clip = viewport}, s1{.clip = viewport};
    AnalyticalPath p0, p1;
    std::vector<std::pair<AnalyticalState, AnalyticalState>> stack;
    struct MaskPair {
        AnalyticalState saved0, saved1;
        bool changed = false;
        size_t save_depth = 0;
    };
    std::vector<MaskPair> masks;
    enum class GradTarget { None, Fill, Stroke, Mask };
    GradTarget grad_target = GradTarget::None;
    bool path_changed = false;
    std::vector<Rect> local_damage;

    CanvasCommandReader reader(frame);
    while (!reader.done()) {
        const auto cmd = reader.next();
        const auto& op = cmd.op;
        std::array<double, 7> v0{}, v1{};
        bool changed = false;
        if (op.animated_operands == 0) {
            for (unsigned i = 0; i < op.operand_count; ++i) {
                v0[i] = v1[i] = std::bit_cast<float>(cmd.words[i]);
            }
        } else {
            for (unsigned i = 0; i < op.operand_count; ++i) {
                const auto w = cmd.words[i];
                if (op.animated_operands & (1u << i)) {
                    v0[i] = resolve(w, before);
                    v1[i] = resolve(w, after);
                    changed |= (v0[i] != v1[i]);
                } else {
                    v0[i] = v1[i] = std::bit_cast<float>(w);
                }
            }
        }

        const bool mask_changed = std::ranges::any_of(masks, [](const MaskPair& m) { return m.changed; });
        if (op.opcode != CanvasOpcode::ColorStop) grad_target = GradTarget::None;
        if (op.opcode >= CanvasOpcode::MoveTo && op.opcode <= CanvasOpcode::ClosePath) {
            path_changed |= changed || s0.transform_changed;
        }

        cairo_matrix_t m0, m1;
        switch (op.opcode) {
        case CanvasOpcode::BeginPath:
            p0.clear();
            p1.clear();
            path_changed = false;
            break;
        case CanvasOpcode::ClosePath:
            break;
        case CanvasOpcode::Rect: {
            if (s0.transform_valid) {
                const bool axis0 = (s0.transform.xy == 0.0 && s0.transform.yx == 0.0);
                p0.add_local_rect(s0.transform, v0[0], v0[1], v0[2], v0[3], axis0);
            }
            if (s1.transform_valid) {
                const bool axis1 = (s1.transform.xy == 0.0 && s1.transform.yx == 0.0);
                p1.add_local_rect(s1.transform, v1[0], v1[1], v1[2], v1[3], axis1);
            }
            break;
        }
        case CanvasOpcode::RoundedRect: {
            if ((s0.transform_valid && (s0.transform.xy != 0.0 || s0.transform.yx != 0.0)) ||
                (s1.transform_valid && (s1.transform.xy != 0.0 || s1.transform.yx != 0.0))) {
                return false;
            }
            if (s0.transform_valid) {
                const double r0 = std::clamp(v0[4], 0., std::min(std::abs(v0[2]), std::abs(v0[3])) * .5);
                p0.add_local_rect(s0.transform, v0[0], v0[1], v0[2], v0[3], r0 == 0.0);
            }
            if (s1.transform_valid) {
                const double r1 = std::clamp(v1[4], 0., std::min(std::abs(v1[2]), std::abs(v1[3])) * .5);
                p1.add_local_rect(s1.transform, v1[0], v1[1], v1[2], v1[3], r1 == 0.0);
            }
            break;
        }
        case CanvasOpcode::Save:
            stack.emplace_back(s0, s1);
            break;
        case CanvasOpcode::Restore:
            if (!masks.empty() && masks.back().save_depth == stack.size())
                throw std::invalid_argument("canvas restore crosses a mask");
            if (!stack.empty()) {
                std::tie(s0, s1) = stack.back();
                stack.pop_back();
            }
            break;
        case CanvasOpcode::Translate:
            cairo_matrix_init_translate(&m0, v0[0], v0[1]);
            apply_matrix(s0, m0, changed);
            if (changed) cairo_matrix_init_translate(&m1, v1[0], v1[1]); else m1 = m0;
            apply_matrix(s1, m1, changed);
            break;
        case CanvasOpcode::Rotate:
            cairo_matrix_init_rotate(&m0, v0[0]);
            apply_matrix(s0, m0, changed);
            if (changed) cairo_matrix_init_rotate(&m1, v1[0]); else m1 = m0;
            apply_matrix(s1, m1, changed);
            break;
        case CanvasOpcode::Scale:
            cairo_matrix_init_scale(&m0, v0[0], v0[1]);
            apply_matrix(s0, m0, changed);
            if (changed) cairo_matrix_init_scale(&m1, v1[0], v1[1]); else m1 = m0;
            apply_matrix(s1, m1, changed);
            break;
        case CanvasOpcode::Transform:
            cairo_matrix_init(&m0, v0[0], v0[1], v0[2], v0[3], v0[4], v0[5]);
            apply_matrix(s0, m0, changed);
            if (changed) cairo_matrix_init(&m1, v1[0], v1[1], v1[2], v1[3], v1[4], v1[5]); else m1 = m0;
            apply_matrix(s1, m1, changed);
            break;
        case CanvasOpcode::FillColor:
            s0.fill_changed = s1.fill_changed = changed;
            break;
        case CanvasOpcode::StrokeColor:
            s0.stroke_changed = s1.stroke_changed = changed;
            break;
        case CanvasOpcode::StrokeWidth:
            s0.line_width = std::max(0., v0[0]);
            s1.line_width = std::max(0., v1[0]);
            s0.width_changed = s1.width_changed = changed;
            break;
        case CanvasOpcode::LinearGradient:
        case CanvasOpcode::RadialGradient: {
            const bool is_fill = (v0[0] == 0.0);
            if ((v1[0] == 0.0) != is_fill) return false;
            grad_target = is_fill ? GradTarget::Fill : GradTarget::Stroke;
            const bool gc = changed || s0.transform_changed;
            if (is_fill) s0.fill_changed = s1.fill_changed = gc;
            else s0.stroke_changed = s1.stroke_changed = gc;
            break;
        }
        case CanvasOpcode::ColorStop:
            if (grad_target == GradTarget::None)
                throw std::invalid_argument("canvas color stop without a gradient");
            if (grad_target == GradTarget::Fill) { s0.fill_changed |= changed; s1.fill_changed |= changed; }
            else if (grad_target == GradTarget::Stroke) { s0.stroke_changed |= changed; s1.stroke_changed |= changed; }
            else if (!masks.empty()) { masks.back().changed |= changed; }
            break;
        case CanvasOpcode::Shadow:
            s0.shadow = {color(v0.data()), v0[4], v0[5], std::max(0., v0[6])};
            s1.shadow = {color(v1.data()), v1[4], v1[5], std::max(0., v1[6])};
            s0.shadow_changed = s1.shadow_changed = changed;
            break;
        case CanvasOpcode::Clip:
            if (!p0.axis_aligned_rect || !p1.axis_aligned_rect) return false;
            s0.clip = intersect(s0.clip, p0.materialize());
            s1.clip = intersect(s1.clip, p1.materialize());
            s0.clip_changed |= path_changed || changed;
            s1.clip_changed |= path_changed || changed;
            break;
        case CanvasOpcode::Fill: {
            if (!p0.empty && !p0.has_bounds) return false;
            if (!p1.empty && !p1.has_bounds) return false;
            const bool affected = mask_changed || changed || path_changed || s0.clip_changed ||
                                  s0.fill_changed || s0.shadow_changed;
            if (affected) {
                if (p0.has_bounds) emit_analytical_damage(local_damage, viewport, s0, p0.materialize());
                if (p1.has_bounds) emit_analytical_damage(local_damage, viewport, s1, p1.materialize());
            }
            break;
        }
        case CanvasOpcode::DrawBitmap: {
            const bool affected = mask_changed || changed || s0.transform_changed ||
                                  s0.clip_changed || s0.shadow_changed;
            if (affected) {
                if (s0.transform_valid && v0[2] > 0 && v0[3] > 0) {
                    emit_analytical_damage(local_damage, viewport, s0,
                                           transform_rect_aabb(s0.transform, v0[0], v0[1], v0[2], v0[3]));
                }
                if (s1.transform_valid && v1[2] > 0 && v1[3] > 0) {
                    emit_analytical_damage(local_damage, viewport, s1,
                                           transform_rect_aabb(s1.transform, v1[0], v1[1], v1[2], v1[3]));
                }
            }
            break;
        }
        case CanvasOpcode::ParagraphGeometry:
            break;
        case CanvasOpcode::PushLinearGradientMask:
            if (masks.size() == CanvasTape::max_mask_depth)
                throw std::invalid_argument("canvas mask stack too deep");
            masks.push_back({s0, s1, changed || s0.transform_changed, stack.size()});
            grad_target = GradTarget::Mask;
            break;
        case CanvasOpcode::PopMask:
            if (masks.empty() || masks.back().save_depth != stack.size())
                throw std::invalid_argument("unbalanced canvas mask");
            s0 = masks.back().saved0;
            s1 = masks.back().saved1;
            masks.pop_back();
            break;
        default:
            return false;
        }
    }
    if (!masks.empty()) throw std::invalid_argument("unclosed canvas mask");
    out_damage = std::move(local_damage);
    return true;
}

} // namespace

} // namespace canvas_detail

using namespace canvas_detail;

AnimSlot AnimSlots::create(float value) {
    if (!std::isfinite(value)) throw std::invalid_argument("non-finite animation value");
    const std::lock_guard lock(mutex_);
    if (values_.size() == std::numeric_limits<uint32_t>::max()) throw std::length_error("canvas animation slots exhausted");
    values_.push_back(value);
    return {static_cast<uint32_t>(values_.size())};
}

void AnimSlots::set(AnimSlot slot, float value) {
    if (!std::isfinite(value)) throw std::invalid_argument("non-finite animation value");
    const std::lock_guard lock(mutex_);
    if (slot.id == 0 || slot.id > values_.size()) throw std::out_of_range("canvas animation slot");
    values_[slot.id - 1] = value;
}

std::vector<float> AnimSlots::snapshot() const {
    const std::lock_guard lock(mutex_);
    return values_;
}

CanvasTextMetrics measure_text(std::string_view text, CanvasFont font, AnimSnapshot slots) {
    const auto size = font.size.slot.id ? resolve(font.size.slot.id, slots) : font.size.value;
    if (size <= 0 || !std::isfinite(size)) return {};
    const auto cr = make_context(nullptr);
    const auto layout = text_layout(cr.get(), text, font.family, size, font.tabular_nums);
    PangoRectangle logical;
    pango_layout_get_extents(layout.get(), nullptr, &logical);
    const auto baseline = pango_layout_get_baseline(layout.get());
    return {static_cast<float>(text_width_and_path(layout.get(), text, font.tabular_nums)),
            float(baseline - logical.y) / PANGO_SCALE,
            float(logical.y + logical.height - baseline) / PANGO_SCALE};
}

bool is_point_in_path(CanvasFrame frame, float x, float y, FillRule rule, AnimSnapshot slots) {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    const auto cr = make_context(nullptr);
    replay(cr.get(), frame, slots);
    cairo_identity_matrix(cr.get());
    cairo_set_fill_rule(cr.get(), fill_rule(rule == FillRule::EvenOdd));
    return cairo_in_fill(cr.get(), x, y);
}

bool is_point_in_stroke(CanvasFrame frame, float x, float y, AnimSnapshot slots) {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    const auto cr = make_context(nullptr);
    if (!replay(cr.get(), frame, slots) || cairo_get_line_width(cr.get()) <= 0) return false;
    double user_x = x, user_y = y;
    cairo_device_to_user(cr.get(), &user_x, &user_y);
    return cairo_in_stroke(cr.get(), user_x, user_y);
}

std::vector<Rect> compute_damage_rects(CanvasFrame frame, AnimSnapshot before,
                                       AnimSnapshot after, Rect viewport) {
    std::vector<Rect> damage;
    if (viewport.w <= 0 || viewport.h <= 0 || std::ranges::equal(before, after)) return damage;
    if (try_compute_analytical_damage(frame, before, after, viewport, damage)) return damage;

    const auto add = [&](cairo_t* cr, const Draw& draw) {
        if (!draw.changed) return;
        const auto area = path_bounds(cr, draw.stroke);
        if (area.w <= 0 || area.h <= 0) return;
        const auto clip = intersect(viewport, clip_bounds(cr));
        const auto push_padded = [&](double left, double top, double right, double bottom) {
            const Rect rect = intersect(clip, bounds(std::floor(left - 1), std::floor(top - 1),
                                                     std::ceil(right + 1), std::ceil(bottom + 1)));
            add_damage_rect(damage, rect);
        };
        const double right = double(area.x) + area.w;
        const double bottom = double(area.y) + area.h;
        push_padded(area.x, area.y, right, bottom);
        if (draw.shadow.color[3] > 0) {
            const auto r = shadow_radius(draw.shadow);
            push_padded(area.x + draw.shadow.x - r, area.y + draw.shadow.y - r,
                        right + draw.shadow.x + r, bottom + draw.shadow.y + r);
        }
    };
    // A finite recording surface provides the initial viewport clip for extents.
    const cairo_rectangle_t region{viewport.x, viewport.y, viewport.w, viewport.h};
    const Surface surface(cairo_recording_surface_create(CAIRO_CONTENT_COLOR_ALPHA, &region),
                          cairo_surface_destroy);
    const auto old_context = make_context(surface.get());
    replay(old_context.get(), frame, before, add, &after);
    const auto new_context = make_context(surface.get());
    replay(new_context.get(), frame, after, add, &before);
    return damage;
}

} // namespace kova::ui
