#include "canvas_replay.hpp"

#include <webp/decode.h>
#include <webp/encode.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <thread>

namespace kova::ui {
namespace {

using namespace canvas_detail;

void validate_size(int width, int height) {
    if (width <= 0 || height <= 0) throw std::invalid_argument("canvas size must be positive");
}

Surface make_image(cairo_format_t format, int width, int height) {
    Surface result(cairo_image_surface_create(format, width, height), cairo_surface_destroy);
    check_status(cairo_surface_status(result.get()));
    return result;
}

RgbaPixel read_pixel(const uint8_t* address) {
    uint32_t argb;
    std::memcpy(&argb, address, sizeof(argb));
    const unsigned alpha = argb >> 24;
    if (!alpha) return {};
    if (alpha == 255u) {
        return {static_cast<uint8_t>(argb >> 16),
                static_cast<uint8_t>(argb >> 8),
                static_cast<uint8_t>(argb),
                255u};
    }
    const auto channel = [=](unsigned shift) {
        return static_cast<uint8_t>(std::min(255u, (((argb >> shift) & 255) * 255 + alpha / 2) / alpha));
    };
    return {channel(16), channel(8), channel(0), static_cast<uint8_t>(alpha)};
}

void paint_path(cairo_t* cr, bool stroke) {
    if (stroke) cairo_stroke_preserve(cr);
    else cairo_fill_preserve(cr);
}

void blur_row_horizontal(uint8_t* row, size_t w, size_t reach, uint64_t count, std::span<uint8_t> scratch) {
    const uint64_t half = count / 2;
    uint64_t sum = 0;
    const size_t preload = std::min(w, reach);
    for (size_t x = 0; x < preload; ++x) sum += row[x];
    for (size_t x = 0; x < w; ++x) {
        if (x + reach < w) sum += row[x + reach];
        scratch[x] = static_cast<uint8_t>((sum + half) / count);
        if (x >= reach) sum -= row[x - reach];
    }
    std::memcpy(row, scratch.data(), w);
}

void blur_mask(cairo_surface_t* surface, int radius) {
    if (radius <= 0) return;
    cairo_surface_flush(surface);
    auto* pixels = cairo_image_surface_get_data(surface);
    const size_t stride = cairo_image_surface_get_stride(surface);
    const size_t w = cairo_image_surface_get_width(surface);
    const size_t h = cairo_image_surface_get_height(surface);
    if (w == 0 || h == 0) return;

    const size_t reach = static_cast<size_t>(radius);
    const uint64_t count = 2ull * reach + 1ull;
    const uint64_t half = count / 2ull;

    std::vector<uint8_t> line(w);
    for (size_t y = 0; y < h; ++y) {
        blur_row_horizontal(pixels + y * stride, w, reach, count, line);
    }

    // Sequential row-streaming vertical box blur (eliminates stride cache thrashing)
    std::vector<uint64_t> col_sums(w, 0);
    const size_t preload_rows = std::min(h, reach);
    for (size_t y = 0; y < preload_rows; ++y) {
        const uint8_t* src = pixels + y * stride;
        for (size_t x = 0; x < w; ++x) col_sums[x] += src[x];
    }

    std::vector<uint8_t> ring(reach * w);
    for (size_t y = 0; y < h; ++y) {
        uint8_t* cur = pixels + y * stride;
        uint8_t* ring_slot = ring.data() + (y % reach) * w;
        if (y + reach < h) {
            const uint8_t* add_row = pixels + (y + reach) * stride;
            if (y >= reach) {
                for (size_t x = 0; x < w; ++x) {
                    const uint64_t s = col_sums[x] + add_row[x];
                    const uint8_t orig = cur[x];
                    cur[x] = static_cast<uint8_t>((s + half) / count);
                    col_sums[x] = s - ring_slot[x];
                    ring_slot[x] = orig;
                }
            } else {
                for (size_t x = 0; x < w; ++x) {
                    const uint64_t s = col_sums[x] + add_row[x];
                    ring_slot[x] = cur[x];
                    cur[x] = static_cast<uint8_t>((s + half) / count);
                    col_sums[x] = s;
                }
            }
        } else {
            if (y >= reach) {
                for (size_t x = 0; x < w; ++x) {
                    const uint64_t s = col_sums[x];
                    const uint8_t orig = cur[x];
                    cur[x] = static_cast<uint8_t>((s + half) / count);
                    col_sums[x] = s - ring_slot[x];
                    ring_slot[x] = orig;
                }
            } else {
                for (size_t x = 0; x < w; ++x) {
                    ring_slot[x] = cur[x];
                    cur[x] = static_cast<uint8_t>((col_sums[x] + half) / count);
                }
            }
        }
    }
    cairo_surface_mark_dirty(surface);
}

void paint_shadow(cairo_t* cr, const Draw& draw) {
    const auto& shadow = draw.shadow;
    const auto& c = shadow.color;
    if (c[3] <= 0) return;

    const auto shape = path_bounds(cr, draw.stroke);
    const auto clip = clip_bounds(cr);
    if (shape.w <= 0 || shape.h <= 0 || clip.w <= 0 || clip.h <= 0) return;
    const double r = shadow_radius(shadow);

    // Include source pixels outside the output clip. Their blur can still
    // contribute to a visible shadow, including during a clipped repaint.
    const double left = std::floor(std::max(double(clip.x), shape.x + shadow.x) - r - 1);
    const double top = std::floor(std::max(double(clip.y), shape.y + shadow.y) - r - 1);
    const double right = std::ceil(std::min(double(clip.x) + clip.w, shape.x + shape.w + shadow.x) + r + 1);
    const double bottom = std::ceil(std::min(double(clip.y) + clip.h, shape.y + shape.h + shadow.y) + r + 1);
    const double w = right - left, h = bottom - top;
    if (w <= 0 || h <= 0) return;
    if (std::max({w, h, r}) > std::numeric_limits<int>::max())
        throw std::length_error("canvas shadow exceeds raster limits");

    const auto mask = make_image(CAIRO_FORMAT_A8, static_cast<int>(w), static_cast<int>(h));
    const auto shadow_cr = make_context(mask.get());
    auto* out = shadow_cr.get();
    cairo_matrix_t matrix;
    cairo_get_matrix(cr, &matrix);
    const auto translated = [&](cairo_matrix_t m) {
        m.x0 += shadow.x - left;
        m.y0 += shadow.y - top;
        return m;
    };
    auto source_matrix = translated(draw.source_transform);
    cairo_set_matrix(out, &source_matrix);
    cairo_set_source(out, cairo_get_source(cr));
    auto path_matrix = translated(matrix);
    cairo_set_matrix(out, &path_matrix);
    const Path path(cairo_copy_path(cr), cairo_path_destroy);
    check_status(path->status);
    cairo_append_path(out, path.get());
    cairo_set_fill_rule(out, cairo_get_fill_rule(cr));
    cairo_set_line_width(out, cairo_get_line_width(cr));
    paint_path(out, draw.stroke);
    check_status(cairo_status(out));
    if (r > 0) blur_mask(mask.get(), static_cast<int>(r));

    cairo_save(cr);
    cairo_identity_matrix(cr);
    cairo_set_source_rgba(cr, c[0], c[1], c[2], c[3]);
    cairo_mask_surface(cr, mask.get(), left, top);
    cairo_restore(cr);
}

void render_into(cairo_surface_t* target, CanvasFrame frame, AnimSnapshot slots,
                 std::span<const Rect> damage) {
    const auto cr = make_context(target);
    for (const auto& rect : damage) {
        if (!std::isfinite(rect.x) || !std::isfinite(rect.y) ||
            !std::isfinite(rect.w) || !std::isfinite(rect.h))
            throw std::invalid_argument("invalid canvas damage rectangle");
        if (rect.w > 0 && rect.h > 0) cairo_rectangle(cr.get(), rect.x, rect.y, rect.w, rect.h);
    }
    cairo_clip(cr.get());
    cairo_set_operator(cr.get(), CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr.get());
    cairo_set_operator(cr.get(), CAIRO_OPERATOR_OVER);
    replay(cr.get(), frame, slots, [](cairo_t* context, const Draw& draw) {
        paint_shadow(context, draw);
        paint_path(context, draw.stroke);
    });
}

cairo_status_t write_png(void* closure, const unsigned char* data, unsigned int length) noexcept {
    auto& bytes = *static_cast<std::vector<uint8_t>*>(closure);
    try {
        bytes.insert(bytes.end(), data, data + length);
        return CAIRO_STATUS_SUCCESS;
    } catch (...) {
        return CAIRO_STATUS_WRITE_ERROR;
    }
}

class ImageWorker {
public:
    ImageWorker() : worker_([this] { run(); }) {}

    ~ImageWorker() {
        {
            const std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_one();
        worker_.join();
    }

    template<class Result>
    std::future<Result> submit(std::packaged_task<Result()> task) {
        auto result = task.get_future();
        {
            const std::lock_guard lock(mutex_);
            tasks_.emplace_back(std::move(task));
        }
        ready_.notify_one();
        return result;
    }

private:
    void run() {
        for (;;) {
            std::packaged_task<void()> task;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
                if (tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            task();
        }
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::packaged_task<void()>> tasks_;
    bool stopping_ = false;
    std::thread worker_;
};

ImageWorker& image_worker() {
    static ImageWorker worker;
    return worker;
}

cairo_status_t read_png(void* data, unsigned char* out, unsigned int length) noexcept {
    auto& bytes = *static_cast<std::span<const uint8_t>*>(data);
    if (length > bytes.size()) return CAIRO_STATUS_READ_ERROR;
    std::memcpy(out, bytes.data(), length);
    bytes = bytes.subspan(length);
    return CAIRO_STATUS_SUCCESS;
}

CanvasBitmap decode_bitmap(std::span<const uint8_t> bytes) {
    constexpr std::array<uint8_t, 8> png_magic{137, 80, 78, 71, 13, 10, 26, 10};
    if (bytes.size() >= 24 && std::ranges::equal(bytes.first(8), png_magic)) {
        const auto png_word = [&](size_t start) {
            uint32_t word = 0;
            for (unsigned i = 0; i < 4; ++i) word = (word << 8) | bytes[start + i];
            return word;
        };
        const auto width = png_word(16), height = png_word(20);
        if (png_word(8) != 13 || png_word(12) != 0x49484452 || !valid_bitmap_size(width, height))
            throw std::invalid_argument("invalid canvas PNG dimensions");
        const Surface image(cairo_image_surface_create_from_png_stream(read_png, &bytes), cairo_surface_destroy);
        check_status(cairo_surface_status(image.get()));
        const auto format = cairo_image_surface_get_format(image.get());
        if ((format != CAIRO_FORMAT_ARGB32 && format != CAIRO_FORMAT_RGB24) ||
            cairo_image_surface_get_width(image.get()) != static_cast<int>(width) ||
            cairo_image_surface_get_height(image.get()) != static_cast<int>(height))
            throw std::invalid_argument("unsupported canvas PNG image");
        CanvasBitmap result{width, height, std::vector<uint8_t>(size_t{width} * height * 4)};
        cairo_surface_flush(image.get());
        const auto* pixels = cairo_image_surface_get_data(image.get());
        const size_t stride = cairo_image_surface_get_stride(image.get());
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const auto* at = pixels + y * stride + size_t{x} * 4;
                RgbaPixel pixel;
                if (format == CAIRO_FORMAT_RGB24) {
                    uint32_t rgb;
                    std::memcpy(&rgb, at, sizeof(rgb));
                    pixel = {static_cast<uint8_t>(rgb >> 16), static_cast<uint8_t>(rgb >> 8),
                             static_cast<uint8_t>(rgb), 255};
                } else {
                    pixel = read_pixel(at);
                }
                const auto offset = (size_t{y} * width + x) * 4;
                result.rgba[offset] = pixel.r;
                result.rgba[offset + 1] = pixel.g;
                result.rgba[offset + 2] = pixel.b;
                result.rgba[offset + 3] = pixel.a;
            }
        }
        return result;
    }
    int width, height;
    if (!WebPGetInfo(bytes.data(), bytes.size(), &width, &height) ||
        !valid_bitmap_size(static_cast<uint32_t>(width), static_cast<uint32_t>(height)))
        throw std::invalid_argument("invalid canvas WebP image");
    CanvasBitmap result{static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                        std::vector<uint8_t>(size_t(width) * height * 4)};
    if (!WebPDecodeRGBAInto(bytes.data(), bytes.size(), result.rgba.data(), result.rgba.size(), width * 4))
        throw std::invalid_argument("could not decode canvas WebP image");
    return result;
}

uint64_t new_request_id() {
    static std::atomic<uint64_t> next{1};
    auto id = next.load(std::memory_order_relaxed);
    do {
        if (id == std::numeric_limits<uint64_t>::max())
            throw std::length_error("canvas export request IDs exhausted");
    } while (!next.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
    return id;
}

} // namespace

BitmapHandle decode_canvas_bitmap(std::span<const uint8_t> encoded) {
    if (encoded.empty() || encoded.size() > CanvasTape::max_bytes)
        throw std::invalid_argument("invalid encoded canvas bitmap size");
    return image_worker().submit(std::packaged_task<CanvasBitmap()>(
        [bytes = std::vector<uint8_t>(encoded.begin(), encoded.end())] {
            return decode_bitmap(bytes);
        })).share();
}

struct CanvasRaster::Image {
    Image(int w, int h) : width(w), height(h), surface(make_image(CAIRO_FORMAT_ARGB32, w, h)) {}
    int width, height;
    Surface surface;
};

CanvasRaster::CanvasRaster(int width, int height) {
    validate_size(width, height);
    image_ = std::make_unique<Image>(width, height);
}

CanvasRaster::~CanvasRaster() = default;

void CanvasRaster::render(CanvasFrame frame, AnimSnapshot slots) {
    const Rect area{0, 0, static_cast<float>(image_->width), static_cast<float>(image_->height)};
    redraw(frame, slots, std::span(&area, 1));
}

void CanvasRaster::render_tape(CanvasTape tape) {
    validate_canvas_tape(tape);
    render(tape.bytes);
}

void CanvasRaster::redraw(CanvasFrame frame, AnimSnapshot slots, std::span<const Rect> damage) {
    if (!damage.empty()) render_into(image_->surface.get(), frame, slots, damage);
}

RgbaPixel CanvasRaster::pixel_at(int x, int y) const {
    if (x < 0 || y < 0 || x >= image_->width || y >= image_->height)
        throw std::out_of_range("canvas pixel");
    auto* surface = image_->surface.get();
    cairo_surface_flush(surface);
    const size_t stride = cairo_image_surface_get_stride(surface);
    return read_pixel(cairo_image_surface_get_data(surface) + size_t(y) * stride + size_t(x) * 4);
}

bool CanvasRaster::probe_far_corner(RgbaPixel expected) const {
    return pixel_at(image_->width - 1, image_->height - 1) == expected;
}

std::vector<uint8_t> CanvasRaster::encode(CanvasImageFormat format) const {
    auto* surface = image_->surface.get();
    cairo_surface_flush(surface);
    if (format == CanvasImageFormat::PNG) {
        std::vector<uint8_t> bytes;
        check_status(cairo_surface_write_to_png_stream(surface, write_png, &bytes));
        return bytes;
    }
    if (format != CanvasImageFormat::WebP) throw std::invalid_argument("unknown canvas export format");
    const auto width = image_->width, height = image_->height;
    if (width > WEBP_MAX_DIMENSION || height > WEBP_MAX_DIMENSION)
        throw std::length_error("canvas size exceeds WebP limits");
    const auto stride = cairo_image_surface_get_stride(surface);
    const auto* data = cairo_image_surface_get_data(surface);
    std::vector<uint8_t> rgba(size_t(width) * height * 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const auto p = read_pixel(data + size_t(y) * stride + size_t(x) * 4);
            const size_t at = (size_t(y) * width + x) * 4;
            rgba[at] = p.r;
            rgba[at + 1] = p.g;
            rgba[at + 2] = p.b;
            rgba[at + 3] = p.a;
        }
    }
    uint8_t* bytes = nullptr;
    const size_t length = WebPEncodeLosslessRGBA(rgba.data(), width, height, width * 4, &bytes);
    const std::unique_ptr<uint8_t, decltype(&WebPFree)> encoded(bytes, WebPFree);
    if (!length) throw std::runtime_error("WebP encoding failed");
    return {encoded.get(), encoded.get() + length};
}

Canvas::Canvas(int width, int height) : width_(width), height_(height) {
    validate_size(width, height);
}

void Canvas::resize(int width, int height) {
    validate_size(width, height);
    if (width == width_ && height == height_) return;
    width_ = width;
    height_ = height;
    raster_.reset();
}

std::vector<Rect> Canvas::repaint() {
    auto slots = animations_.snapshot();
    const auto revision = recorder_.revision();
    const Rect area{0, 0, static_cast<float>(width_), static_cast<float>(height_)};
    std::vector<Rect> damage;
    if (!raster_ || painted_revision_ != revision) {
        auto raster = std::make_unique<CanvasRaster>(width_, height_);
        raster->render(recorder_.frame(), slots);
        damage.push_back(area);
        raster_ = std::move(raster);
    } else {
        damage = compute_damage_rects(recorder_.frame(), painted_slots_, slots, area);
        try {
            raster_->redraw(recorder_.frame(), slots, damage);
        } catch (...) {
            raster_.reset();
            throw;
        }
    }
    painted_revision_ = revision;
    painted_slots_ = std::move(slots);
    return damage;
}

const CanvasRaster& Canvas::raster() const {
    if (!raster_) throw std::logic_error("canvas needs a repaint");
    return *raster_;
}

CanvasExportRequest OffscreenCanvas::export_image(CanvasImageFormat format) const {
    const auto id = new_request_id();
    const auto frame = context().frame();
    auto job = [id, width = width(), height = height(), format, slots = animations().snapshot(),
                bytes = std::vector(frame.begin(), frame.end())] {
        CanvasRaster raster(width, height);
        raster.render(bytes, slots);
        return CanvasExport{id, raster.encode(format)};
    };
    return {id, image_worker().submit(std::packaged_task<CanvasExport()>(std::move(job)))};
}

bool OffscreenCanvas::probe_far_corner(RgbaPixel expected) const {
    CanvasRaster raster(width(), height());
    raster.render(context().frame(), animations().snapshot());
    return raster.probe_far_corner(expected);
}

} // namespace kova::ui
