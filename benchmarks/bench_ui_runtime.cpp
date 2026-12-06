#include "kova/ui/gpu_view.hpp"
#include "kova/ui/shader_view.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/view_backend/view_hir.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <source_location>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace kova::ui;
using namespace kova::view_backend;
using Clock = std::chrono::steady_clock;

constexpr size_t kReactiveNodes = 10000;
constexpr uint32_t kRows = 100;
constexpr uint32_t kColumns = static_cast<uint32_t>(kReactiveNodes / kRows);

void check(bool condition, std::string_view message = "check failed",
           const std::source_location location = std::source_location::current()) {
    if (condition) return;
    throw std::runtime_error(std::string(location.file_name()) + ':' +
                             std::to_string(location.line()) + ": " + std::string(message));
}

enum class Mode { All, Reactive, Fps };

struct Options {
    Mode mode = Mode::All;
    size_t samples = 31;
    size_t warmup = 4;
    size_t frames = 121;
    bool smoke = false;
    bool json = false;
};

size_t parse_size(std::string_view value, std::string_view flag) {
    size_t result = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || result == 0)
        throw std::invalid_argument("invalid " + std::string(flag));
    return result;
}

Options parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const auto value = [&](std::string_view flag) -> std::string_view {
            if (arg.starts_with(flag) && arg.size() > flag.size() &&
                (arg[flag.size()] == '=' || arg[flag.size()] == ':'))
                return arg.substr(flag.size() + 1);
            if (arg == flag && i + 1 < argc) return argv[++i];
            throw std::invalid_argument("missing value for " + std::string(flag));
        };
        if (arg == "--help" || arg == "-h") {
            std::cout
                << "usage: kova_ui_runtime_bench [--mode=all|reactive|fps] [--samples=N]\n"
                   "       [--warmup=N] [--frames=N] [--smoke] [--json]\n";
            std::exit(0);
        }
        if (arg == "--json") options.json = true;
        else if (arg == "--smoke") {
            options.smoke = true;
            options.samples = 5;
            options.warmup = 1;
            options.frames = 11;
        } else if (arg == "--mode" || arg.starts_with("--mode=")) {
            const auto mode = value("--mode");
            if (mode == "all") options.mode = Mode::All;
            else if (mode == "reactive") options.mode = Mode::Reactive;
            else if (mode == "fps") options.mode = Mode::Fps;
            else throw std::invalid_argument("unknown benchmark mode '" + std::string(mode) + "'");
        } else if (arg == "--samples" || arg.starts_with("--samples=")) {
            options.samples = parse_size(value("--samples"), "--samples");
        } else if (arg == "--warmup" || arg.starts_with("--warmup=")) {
            options.warmup = parse_size(value("--warmup"), "--warmup");
        } else if (arg == "--frames" || arg.starts_with("--frames=")) {
            options.frames = parse_size(value("--frames"), "--frames");
        } else {
            throw std::invalid_argument("unknown benchmark argument '" + std::string(arg) + "'");
        }
    }
    return options;
}

struct TimingSummary {
    size_t samples = 0;
    double total_ms = 0;
    double mean_ms = 0;
    double p50_ms = 0;
    double p95_ms = 0;
    double max_ms = 0;
    double fps = 0;
};

TimingSummary summarize(std::vector<double> milliseconds, double wall_seconds) {
    check(!milliseconds.empty(), "benchmark has no samples");
    std::ranges::sort(milliseconds);
    const auto percentile = [&](double fraction) {
        const auto index = static_cast<size_t>(
            std::ceil(fraction * static_cast<double>(milliseconds.size())) - 1.0);
        return milliseconds[std::min(index, milliseconds.size() - 1)];
    };
    double total = 0;
    for (const auto value : milliseconds) total += value;
    return {
        .samples = milliseconds.size(),
        .total_ms = total,
        .mean_ms = total / static_cast<double>(milliseconds.size()),
        .p50_ms = percentile(0.50),
        .p95_ms = percentile(0.95),
        .max_ms = milliseconds.back(),
        .fps = wall_seconds > 0
            ? static_cast<double>(milliseconds.size()) / wall_seconds
            : 0,
    };
}

ExprInstruction literal(CodecId codec, uint64_t bits) {
    return {ExprOp::Literal, {codec, bits, {}}, 0};
}

ExprInstruction signal(uint32_t import) {
    return {ExprOp::ReadSignal, {}, import};
}

PropertyWrite prop(PropertyId id, const ExprInstruction& value) {
    return {id, property_schema(id)->dirty_tier, value.value};
}

PropertyWrite dimension(PropertyId id, float value) {
    return prop(id, literal(CodecId::F32, std::bit_cast<uint32_t>(value)));
}

ViewNode node(uint32_t slot, PrimitiveKind kind = PrimitiveKind::View) {
    ViewNode result;
    result.structural_slot_id = slot;
    result.primitive = kind;
    return result;
}

void reactive_binding(ViewNode& target, PropertyId property,
                      std::vector<ExprInstruction> expression) {
    target.rx_bindings.push_back({property, property_schema(property)->dirty_tier,
                                  std::move(expression)});
}

ViewHirUnit reactive_fixture() {
    ViewHirUnit unit;
    unit.field_imports = {
        {1, 0, CodecId::SignalHandle8, 8, 0, 8},
        {1, 1, CodecId::SignalHandle8, 8, 8, 8},
    };
    unit.style_constants = {
        {{{PropertyId::Width, DirtyTier::DIRTY_LAYOUT,
           {CodecId::F32, std::bit_cast<uint32_t>(4000.0f), {}}},
          {PropertyId::Height, DirtyTier::DIRTY_LAYOUT,
           {CodecId::F32, std::bit_cast<uint32_t>(4000.0f), {}}}}},
        {{{PropertyId::Width, DirtyTier::DIRTY_LAYOUT,
           {CodecId::F32, std::bit_cast<uint32_t>(4000.0f), {}}},
          {PropertyId::Height, DirtyTier::DIRTY_LAYOUT,
           {CodecId::F32, std::bit_cast<uint32_t>(40.0f), {}}},
          {PropertyId::Direction, DirtyTier::DIRTY_LAYOUT,
           {CodecId::EnumTag32, 0, {}}}}},
        {{{PropertyId::Width, DirtyTier::DIRTY_LAYOUT,
           {CodecId::F32, std::bit_cast<uint32_t>(40.0f), {}}},
          {PropertyId::Height, DirtyTier::DIRTY_LAYOUT,
           {CodecId::F32, std::bit_cast<uint32_t>(40.0f), {}}}}},
    };

    auto& nodes = unit.templates.emplace_back().nodes;
    nodes.reserve(kReactiveNodes + kRows + 1);
    nodes.push_back(node(1));
    for (uint32_t row = 0; row < kRows; ++row) {
        const auto row_index = static_cast<uint32_t>(nodes.size());
        nodes.front().children.push_back({
            ChildKind::Node, row_index, kNoIndex, row + 2, {},
        });
        auto row_node = node(row + 2);
        row_node.style_idx = 1;
        nodes.push_back(row_node);
        for (uint32_t column = 0; column < kColumns; ++column) {
            const auto label_index = static_cast<uint32_t>(nodes.size());
            nodes[row_index].children.push_back({
                ChildKind::Node, label_index, kNoIndex, kRows + 2 + row * kColumns + column, {},
            });
            auto label = node(kRows + 2 + row * kColumns + column, PrimitiveKind::Text);
            label.style_idx = 2;
            label.props = {{PropertyId::Text, DirtyTier::DIRTY_LAYOUT,
                            {CodecId::GermanString24, 0, "1000"}}};
            reactive_binding(label, PropertyId::Text,
                             {signal(0), {ExprOp::ToString, {}, 0}});
            reactive_binding(label, PropertyId::Bg, {signal(1)});
            nodes.push_back(std::move(label));
        }
    }
    return unit;
}

struct ReactiveBenchmark {
    size_t nodes = kReactiveNodes;
    size_t total_nodes = 0;
    TimingSummary text_fanout;
    TimingSummary paint_fanout;
    size_t text_mount_ops = 0;
    size_t text_relayout_nodes = 0;
    size_t paint_mount_ops = 0;
    size_t paint_relayout_nodes = 0;
    double initial_mount_ms = 0;
};

ReactiveBenchmark benchmark_reactive(const Options& options) {
    ReactiveBenchmark benchmark;
    SimWindow sim({4000, 4000});
    const auto text = sim.create_signal({CodecId::I64, 1000, {}});
    const auto paint = sim.create_signal({CodecId::U32, 0, {}});
    const auto unit = reactive_fixture();
    benchmark.total_nodes = [&] {
        size_t count = 0;
        for (const auto& view : unit.templates) count += view.nodes.size();
        return count;
    }();
    HirHostBindings host;
    host.resolve_signal = [&](const FieldImport& import) {
        return import.field_id == 0 ? text : paint;
    };
    const auto mount_start = Clock::now();
    sim.mount_view_hir(unit, std::move(host));
    benchmark.initial_mount_ms = std::chrono::duration<double, std::milli>(
        Clock::now() - mount_start).count();
    check(!sim.has_layout_overflow(), "10k reactive layout overflowed");
    check(!sim.has_overlapping_hitboxes(), "10k reactive hitboxes overlap");

    const auto run = [&](SignalId signal, CodecId codec, PropertyId property,
                         size_t& mount_ops, size_t& relayout_nodes) {
        for (size_t i = 0; i < options.warmup; ++i) {
            const uint64_t bits = codec == CodecId::I64 ? 1100 + i : 1 + i % 2;
            sim.set_signal(signal, {codec, bits, {}});
            (void)sim.commit();
        }
        std::vector<double> samples;
        samples.reserve(options.samples);
        const auto total_start = Clock::now();
        for (size_t i = 0; i < options.samples; ++i) {
            const uint64_t bits = codec == CodecId::I64 ? 2000 + i % 2 : 10 + i % 2;
            const auto start = Clock::now();
            sim.set_signal(signal, {codec, bits, {}});
            const auto batch = sim.commit();
            const auto end = Clock::now();
            samples.push_back(std::chrono::duration<double, std::milli>(end - start).count());
            check(batch.size() == kReactiveNodes, "10k reactive fan-out missed nodes");
            mount_ops = sim.last_commit_mount_ops();
            relayout_nodes = sim.last_commit_relayout_nodes();
            check(mount_ops == kReactiveNodes, "10k reactive mount op count");
            if (property == PropertyId::Text)
                check(relayout_nodes > 0, "text fan-out did not relayout");
            else
                check(relayout_nodes == 0, "paint fan-out caused layout");
        }
        return summarize(std::move(samples),
                         std::chrono::duration<double>(Clock::now() - total_start).count());
    };
    benchmark.text_fanout = run(text, CodecId::I64, PropertyId::Text,
                                benchmark.text_mount_ops, benchmark.text_relayout_nodes);
    benchmark.paint_fanout = run(paint, CodecId::U32, PropertyId::Bg,
                                 benchmark.paint_mount_ops, benchmark.paint_relayout_nodes);
    return benchmark;
}

struct CountCompositor final : ShaderCompositor {
    size_t renders = 0;
    size_t paints = 0;

    void paint_background(NodeId) override {}
    bool render_shader(NodeId, const ShaderFrame&) override {
        ++renders;
        return true;
    }
    void paint_shader(NodeId, const ShaderClip&) override { ++paints; }
    void paint_children(NodeId) override {}
};

constexpr std::string_view shader_source = R"(
struct Uniforms {
    brightness: f32,
}
fn shade(uv: vec2f) -> vec4f {
    return vec4f(uv, uniforms.brightness, 1.0);
}
)";

struct FrameBenchmark {
    TimingSummary shader;
    TimingSummary canvas;
    TimingSummary gpu_view;
};

TimingSummary benchmark_shader(const Options& options) {
    constexpr size_t frames_per_batch = 256;
    ShaderView shader{std::string(shader_source)};
    shader.set_geometry({0, 0, 512, 512}, {0, 0, 512, 512}, 0);
    CountCompositor compositor;
    shader.set_uniform("brightness", 0.0f);
    shader.composite(1, compositor, 0, 1);
    for (size_t i = 0; i < options.warmup; ++i) {
        shader.set_uniform("brightness", static_cast<float>(i));
        shader.composite(1, compositor, static_cast<float>(i) * 0.016f, 1);
    }
    const auto before = compositor.renders;
    std::vector<double> samples;
    samples.reserve(options.frames * frames_per_batch);
    const auto total_start = Clock::now();
    for (size_t i = 0; i < options.frames; ++i) {
        for (size_t frame = 0; frame < frames_per_batch; ++frame) {
            const auto start = Clock::now();
            shader.set_uniform("brightness",
                               static_cast<float>(i * frames_per_batch + frame + 1));
            shader.composite(1, compositor, static_cast<float>(frame) * 0.016f, 1);
            const auto end = Clock::now();
            samples.push_back(std::chrono::duration<double, std::milli>(end - start).count());
        }
    }
    const auto total_end = Clock::now();
    check(compositor.renders - before == samples.size(),
          "shader frame was not submitted");
    return summarize(std::move(samples),
                     std::chrono::duration<double>(total_end - total_start).count());
}

class CanvasSurface final : public GpuSurface {
public:
    explicit CanvasSurface(size_t pixels) : pixels(pixels) {}
    std::vector<uint32_t> pixels;
};

class CanvasRenderer final : public GpuRenderer {
public:
    void resize(GpuViewport viewport) noexcept override { viewport_ = viewport; }
    std::shared_ptr<const GpuSurface> render(std::stop_token) noexcept override {
        auto surface = std::make_shared<CanvasSurface>(
            static_cast<size_t>(viewport_.pixel_width) * viewport_.pixel_height);
        for (uint32_t y = 0; y < viewport_.pixel_height; ++y) {
            const uint32_t line = (y * 255u / std::max(1u, viewport_.pixel_height - 1)) << 16;
            for (uint32_t x = 0; x < viewport_.pixel_width; ++x) {
                const uint32_t column = x * 127u / std::max(1u, viewport_.pixel_width - 1);
                surface->pixels[static_cast<size_t>(y) * viewport_.pixel_width + x] =
                    0xff000000u | line | column;
            }
        }
        return surface;
    }

private:
    GpuViewport viewport_;
};

class MailboxSurface final : public GpuSurface {
public:
    uint64_t sequence = 0;
};

class MailboxRenderer final : public GpuRenderer {
public:
    void resize(GpuViewport viewport) noexcept override { viewport_ = viewport; }
    std::shared_ptr<const GpuSurface> render(std::stop_token) noexcept override {
        auto surface = std::make_shared<MailboxSurface>();
        surface->sequence = ++sequence_;
        return surface;
    }

private:
    uint64_t sequence_ = 0;
    GpuViewport viewport_;
};

TimingSummary benchmark_gpu_host(std::unique_ptr<GpuRenderer> renderer,
                                 const Options& options) {
    GpuViewHost host(std::move(renderer));
    uint64_t expected_sequence = 1;
    const auto next = [&](Clock::time_point start) {
        const auto deadline = start + std::chrono::seconds(4);
        for (;;) {
            if (auto frame = host.take_frame()) {
                const auto end = Clock::now();
                check(frame->sequence == expected_sequence++, "unexpected GpuView frame sequence");
                return std::chrono::duration<double, std::milli>(end - start).count();
            }
            if (Clock::now() >= deadline)
                throw std::runtime_error("GpuView frame was not published");
            std::this_thread::yield();
        }
    };
    // resize queues a render. Drain it before issuing one request per sample.
    const auto resize_start = Clock::now();
    host.resize({512, 512, 1});
    (void)next(resize_start);
    const auto request = [&] {
        const auto start = Clock::now();
        host.request_frame();
        return next(start);
    };
    for (size_t i = 0; i < options.warmup; ++i) (void)request();

    std::vector<double> samples;
    samples.reserve(options.frames);
    const auto total_start = Clock::now();
    for (size_t i = 0; i < options.frames; ++i) samples.push_back(request());
    const auto total_seconds = std::chrono::duration<double>(
        Clock::now() - total_start).count();
    host.shutdown();
    return summarize(std::move(samples), total_seconds);
}

FrameBenchmark benchmark_fps(const Options& options) {
    return {
        .shader = benchmark_shader(options),
        .canvas = benchmark_gpu_host(std::make_unique<CanvasRenderer>(), options),
        .gpu_view = benchmark_gpu_host(std::make_unique<MailboxRenderer>(), options),
    };
}

std::string json_timing(std::string_view name, const TimingSummary& timing) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(6)
        << "\"" << name << "\":{"
        << "\"samples\":" << timing.samples
        << ",\"total_ms\":" << timing.total_ms
        << ",\"mean_ms\":" << timing.mean_ms
        << ",\"p50_ms\":" << timing.p50_ms
        << ",\"p95_ms\":" << timing.p95_ms
        << ",\"max_ms\":" << timing.max_ms
        << ",\"fps\":" << timing.fps << '}';
    return out.str();
}

void print_json(const Options& options, const ReactiveBenchmark* reactive,
                const FrameBenchmark* frames) {
    std::cout << "{\"schema\":\"kova.ui.bench.runtime.v1\"";
    if (reactive) {
        std::cout << ",\"reactive\":{\"nodes\":" << reactive->nodes
                  << ",\"total_nodes\":" << reactive->total_nodes
                  << ",\"initial_mount_ms\":" << std::fixed << std::setprecision(6)
                  << reactive->initial_mount_ms
                  << ",\"text_mount_ops\":" << reactive->text_mount_ops
                  << ",\"text_relayout_nodes\":" << reactive->text_relayout_nodes
                  << ",\"paint_mount_ops\":" << reactive->paint_mount_ops
                  << ",\"paint_relayout_nodes\":" << reactive->paint_relayout_nodes
                  << ',' << json_timing("text_fanout", reactive->text_fanout)
                  << ',' << json_timing("paint_fanout", reactive->paint_fanout) << '}';
    }
    if (frames) {
        std::cout << ",\"fps\":{"
                  << json_timing("shader", frames->shader) << ','
                  << json_timing("canvas", frames->canvas) << ','
                  << json_timing("gpu_view", frames->gpu_view) << '}';
    }
    std::cout << ",\"samples\":" << options.samples
              << ",\"warmup\":" << options.warmup
              << ",\"frames\":" << options.frames << "}\n";
}

void print_timing(std::string_view label, const TimingSummary& timing) {
    std::cout << "  " << label << ": " << std::fixed << std::setprecision(6) << timing.fps
              << " FPS, P50 " << timing.p50_ms << " ms, P95 " << timing.p95_ms
              << " ms, max " << timing.max_ms << " ms\n";
}

void print_text(const ReactiveBenchmark* reactive, const FrameBenchmark* frames) {
    if (reactive) {
        std::cout << "10k reactive: " << reactive->nodes << " labels (" << reactive->total_nodes
                  << " retained nodes), mount " << reactive->initial_mount_ms << " ms\n";
        std::cout << "  text state+diff+layout: " << reactive->text_mount_ops
                  << " ops / " << reactive->text_relayout_nodes << " reflow nodes, P50 "
                  << reactive->text_fanout.p50_ms << " ms, P95 "
                  << reactive->text_fanout.p95_ms << " ms, " << reactive->text_fanout.fps
                  << " frames/s\n";
        std::cout << "  paint state+diff: " << reactive->paint_mount_ops << " ops / "
                  << reactive->paint_relayout_nodes << " reflow nodes, P50 "
                  << reactive->paint_fanout.p50_ms << " ms, P95 "
                  << reactive->paint_fanout.p95_ms << " ms, " << reactive->paint_fanout.fps
                  << " frames/s\n";
    }
    if (frames) {
        std::cout << "Frame throughput:\n";
        print_timing("shader submission", frames->shader);
        print_timing("canvas software 512x512", frames->canvas);
        print_timing("GpuViewHost mailbox 512x512", frames->gpu_view);
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        const auto options = parse_options(argc, argv);
        std::optional<ReactiveBenchmark> reactive;
        std::optional<FrameBenchmark> frames;
        if (options.mode == Mode::All || options.mode == Mode::Reactive)
            reactive = benchmark_reactive(options);
        if (options.mode == Mode::All || options.mode == Mode::Fps)
            frames = benchmark_fps(options);
        if (options.json) print_json(options, reactive ? &*reactive : nullptr,
                                     frames ? &*frames : nullptr);
        else print_text(reactive ? &*reactive : nullptr, frames ? &*frames : nullptr);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "kova-ui-runtime-bench: " << error.what() << '\n';
        return 2;
    }
}
