#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>

namespace kova::ui {

struct GpuViewport {
    uint32_t pixel_width = 0;
    uint32_t pixel_height = 0;
    float scale = 1;
    [[nodiscard]] static GpuViewport from_logical(double width, double height, float scale) noexcept;
    friend bool operator==(const GpuViewport&, const GpuViewport&) = default;
};

// A platform adapter owns the native resource and any synchronization needed
// by its compositor. Publish only compositor-ready content. A resource must
// stay readable until the compositor releases it, including after a newer
// frame has replaced it in the mailbox.
class GpuSurface {
public:
    virtual ~GpuSurface() = default;
};

struct GpuFrame {
    GpuViewport viewport;
    uint64_t sequence;
    std::shared_ptr<const GpuSurface> surface;
};

class GpuRenderer {
public:
    virtual ~GpuRenderer() = default;
    virtual void resize(GpuViewport viewport) noexcept = 0;
    virtual std::shared_ptr<const GpuSurface> render(std::stop_token stop) noexcept = 0;
    virtual void shutdown() noexcept {}
};

// The presentation thread owns the host and calls resize, take_frame, and
// shutdown. request_frame can also run on the engine thread while the host is
// alive. Requests coalesce. Renderer callbacks run exclusively on the render
// thread and must never wait on either caller thread. Long renders should
// honor the stop token so teardown can join promptly.
class GpuViewHost {
public:
    explicit GpuViewHost(std::unique_ptr<GpuRenderer> renderer);
    ~GpuViewHost();
    GpuViewHost(const GpuViewHost&) = delete;
    GpuViewHost& operator=(const GpuViewHost&) = delete;

    void resize(GpuViewport viewport) noexcept;
    void request_frame() noexcept;
    [[nodiscard]] std::optional<GpuFrame> take_frame() noexcept;
    void shutdown() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Tags shared with x.ui.hatch at the native bridge.
enum class NativeViewKind : uint32_t { AppKit = 1, Win32, Gtk4, Html };
using AppKitView = std::integral_constant<NativeViewKind, NativeViewKind::AppKit>;
using Win32View = std::integral_constant<NativeViewKind, NativeViewKind::Win32>;
using Gtk4View = std::integral_constant<NativeViewKind, NativeViewKind::Gtk4>;
using HtmlView = std::integral_constant<NativeViewKind, NativeViewKind::Html>;

class HatchRegistry;

template <typename T>
class Hatch {
public:
    Hatch() = default;
    // The opaque key used by the typed Kova FFI binding.
    [[nodiscard]] int64_t key() const noexcept { return generation_; }

private:
    explicit Hatch(int64_t generation) : generation_(generation) {}
    int64_t generation_ = 0;
    friend class HatchRegistry;
};

// The raw SDK handle is borrowed. Use it synchronously inside with_view.
// A saved HatchView yields zero after the lease ends or the node is revoked.
template <typename T>
class HatchView {
public:
    [[nodiscard]] uintptr_t raw() const noexcept;

private:
    explicit HatchView(int64_t lease) : lease_(lease) {}
    int64_t lease_;
    friend class HatchRegistry;
};

// Construct, publish, revoke, and destroy on the native UI thread. Keys and
// leases presented on any other thread fail validation.
class HatchRegistry {
public:
    HatchRegistry() = default;
    ~HatchRegistry();
    HatchRegistry(const HatchRegistry&) = delete;
    HatchRegistry& operator=(const HatchRegistry&) = delete;

    template <typename T>
    [[nodiscard]] Hatch<T> publish(uintptr_t sdk_view) {
        return Hatch<T>(publish(sdk_view, T::value));
    }

    template <typename T>
    bool revoke(Hatch<T> hatch) noexcept { return revoke(hatch.key()); }

    void clear() noexcept;

    template <typename T, typename F>
    static bool with_view(Hatch<T> hatch, F&& visit) {
        const int64_t id = acquire(hatch.key(), T::value);
        if (!id) return false;
        const Lease lease{id};
        std::forward<F>(visit)(HatchView<T>(id));
        return true;
    }

private:
    struct Lease {
        int64_t id;
        ~Lease() { release(id); }
    };
    int64_t publish(uintptr_t sdk_view, NativeViewKind kind);
    bool revoke(int64_t generation) noexcept;
    static int64_t acquire(int64_t generation, NativeViewKind kind) noexcept;
    static uintptr_t resolve(int64_t lease, NativeViewKind kind) noexcept;
    static void release(int64_t lease) noexcept;

    const std::thread::id owner_ = std::this_thread::get_id();
    template <typename T> friend class HatchView;
    friend struct HatchBridge;
};

template <typename T>
uintptr_t HatchView<T>::raw() const noexcept { return HatchRegistry::resolve(lease_, T::value); }

} // namespace kova::ui
