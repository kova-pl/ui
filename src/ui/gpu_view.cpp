#include "kova/ui/gpu_view.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>

namespace kova::ui {
namespace {

// One slot belongs to each endpoint. Exchanging the third slot transfers
// ownership in both directions. The ready bit and slot index move together.
template <typename T>
class Latest {
public:
    void publish(T value) noexcept {
        slots_[write_] = std::move(value);
        write_ = middle_.exchange(write_ | ready, std::memory_order_acq_rel) & index;
    }

    bool take(T& value) noexcept {
        if (!(middle_.load(std::memory_order_acquire) & ready)) return false;
        read_ = middle_.exchange(read_, std::memory_order_acq_rel) & index;
        value = std::move(slots_[read_]);
        return true;
    }

    // Both endpoints must have stopped.
    void clear() noexcept { slots_ = {}; }

private:
    static constexpr unsigned ready = 4;
    static constexpr unsigned index = 3;
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    std::array<T, 3> slots_{};
    std::atomic<unsigned> middle_{1};
    unsigned write_ = 0;
    unsigned read_ = 2;
};

struct Resize {
    GpuViewport viewport;
    uint64_t revision = 0;
};

struct Submission {
    GpuFrame frame;
    uint64_t revision = 0;
};

} // namespace

struct GpuViewHost::Impl {
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    std::atomic<uint64_t> wake{0};
    Latest<Resize> sizes;
    Latest<Submission> frames;
    Resize requested;
    std::jthread worker;

    explicit Impl(std::unique_ptr<GpuRenderer> renderer) {
        if (!renderer) throw std::invalid_argument("GpuViewHost requires a renderer");
        worker = std::jthread([this, renderer = std::move(renderer)](std::stop_token stop) mutable {
            run(*renderer, stop);
            renderer->shutdown();
            renderer.reset();
        });
    }

    void request_frame() noexcept {
        wake.fetch_add(1, std::memory_order_release);
        wake.notify_one();
    }

    void run(GpuRenderer& renderer, std::stop_token stop) noexcept {
        uint64_t seen = 0;
        uint64_t sequence = 0;
        Resize size;
        while (!stop.stop_requested()) {
            wake.wait(seen, std::memory_order_acquire);
            if (stop.stop_requested()) break;
            seen = wake.load(std::memory_order_acquire);
            if (sizes.take(size)) renderer.resize(size.viewport);
            if (!size.viewport.pixel_width || !size.viewport.pixel_height || stop.stop_requested()) continue;
            auto surface = renderer.render(stop);
            if (surface && !stop.stop_requested()) {
                frames.publish({{size.viewport, ++sequence, std::move(surface)}, size.revision});
            }
        }
    }
};

GpuViewport GpuViewport::from_logical(double width, double height, float scale) noexcept {
    if (!std::isfinite(scale) || scale <= 0) return {};
    const auto pixels = [scale](double extent) -> uint32_t {
        if (!std::isfinite(extent) || extent <= 0) return 0;
        return static_cast<uint32_t>(std::min(std::ceil(extent * scale),
                                              double{std::numeric_limits<uint32_t>::max()}));
    };
    return {pixels(width), pixels(height), scale};
}

GpuViewHost::GpuViewHost(std::unique_ptr<GpuRenderer> renderer)
    : impl_(std::make_unique<Impl>(std::move(renderer))) {}

GpuViewHost::~GpuViewHost() { shutdown(); }

void GpuViewHost::resize(GpuViewport viewport) noexcept {
    if (!std::isfinite(viewport.scale) || viewport.scale <= 0 ||
        viewport == impl_->requested.viewport || !impl_->worker.joinable()) return;
    impl_->requested = {viewport, impl_->requested.revision + 1};
    impl_->sizes.publish(impl_->requested);
    request_frame();
}

void GpuViewHost::request_frame() noexcept { impl_->request_frame(); }

std::optional<GpuFrame> GpuViewHost::take_frame() noexcept {
    Submission submission;
    if (!impl_->worker.joinable() || !impl_->frames.take(submission) ||
        submission.revision != impl_->requested.revision) return std::nullopt;
    return std::move(submission.frame);
}

void GpuViewHost::shutdown() noexcept {
    if (!impl_->worker.joinable()) return;
    impl_->worker.request_stop();
    request_frame();
    impl_->worker.join();
    impl_->frames.clear();
}

} // namespace kova::ui
