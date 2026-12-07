#include "kova/ui/sim_window.hpp"
#include "kova/ui/workbench.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <new>
#include <source_location>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <malloc.h>
#endif

namespace {

thread_local bool g_track_allocs = false;
thread_local uint64_t g_alloc_count = 0;
thread_local uint64_t g_alloc_bytes = 0;

inline void record_alloc(size_t size) noexcept {
    if (g_track_allocs) {
        ++g_alloc_count;
        g_alloc_bytes += size;
    }
}

void free_aligned_mem(void* ptr) noexcept {
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

} // namespace

// Process-wide heap instrumentation matching Go testing.B -benchmem (B/op, allocs/op).
void* operator new(size_t size) {
    const size_t actual = size == 0 ? 1 : size;
    record_alloc(actual);
    if (auto* ptr = std::malloc(actual)) return ptr;
    throw std::bad_alloc();
}
void* operator new[](size_t size) { return ::operator new(size); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, size_t) noexcept { std::free(ptr); }

void* operator new(size_t size, std::align_val_t alignment) {
    const size_t align = std::max(static_cast<size_t>(alignment), sizeof(void*));
    const size_t actual = std::max(size, size_t{1});
    record_alloc(actual);
#if defined(_WIN32)
    if (auto* ptr = _aligned_malloc(actual, align)) return ptr;
#else
    void* ptr = nullptr;
    if (posix_memalign(&ptr, align, actual) == 0) return ptr;
#endif
    throw std::bad_alloc();
}
void* operator new[](size_t size, std::align_val_t alignment) {
    return ::operator new(size, alignment);
}
void operator delete(void* ptr, std::align_val_t) noexcept { free_aligned_mem(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { free_aligned_mem(ptr); }
void operator delete(void* ptr, size_t, std::align_val_t) noexcept { free_aligned_mem(ptr); }
void operator delete[](void* ptr, size_t, std::align_val_t) noexcept { free_aligned_mem(ptr); }

namespace {

using namespace kova::ui;
using namespace kova::view_backend;
using Clock = std::chrono::steady_clock;

void check(bool condition, std::string_view message = "check failed",
           const std::source_location location = std::source_location::current()) {
    if (condition) return;
    throw std::runtime_error(std::string(location.file_name()) + ':' +
                             std::to_string(location.line()) + ": " + std::string(message));
}

struct Options {
    size_t runs = 6;
    double benchtime_ms = 120.0;
    size_t mount_runs = 6;
    bool smoke = false;
    bool json = false;
    std::string filter;
};

size_t parse_size(std::string_view value, std::string_view flag) {
    size_t result = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || result == 0)
        throw std::invalid_argument("invalid " + std::string(flag));
    return result;
}

Options parse_options(int argc, char** argv) {
    Options opt;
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
                << "usage: kova_ui_mygo_bench [--runs=N] [--benchtime-ms=MS] [--filter=SUBSTR]\n"
                   "       [--smoke] [--json]\n";
            std::exit(0);
        }
        if (arg == "--json") {
            opt.json = true;
        } else if (arg == "--smoke") {
            opt.smoke = true;
            opt.runs = 2;
            opt.benchtime_ms = 15.0;
            opt.mount_runs = 2;
        } else if (arg == "--runs" || arg.starts_with("--runs=")) {
            opt.runs = parse_size(value("--runs"), "--runs");
        } else if (arg == "--benchtime-ms" || arg.starts_with("--benchtime-ms=")) {
            opt.benchtime_ms = static_cast<double>(parse_size(value("--benchtime-ms"), "--benchtime-ms"));
        } else if (arg == "--filter" || arg.starts_with("--filter=")) {
            opt.filter = std::string(value("--filter"));
        } else {
            throw std::invalid_argument("unknown benchmark argument '" + std::string(arg) + "'");
        }
    }
    return opt;
}

struct BenchMetrics {
    std::string suite;
    std::string name;
    size_t runs = 0;
    size_t ops_per_run = 0;
    double median_ns = 0.0;
    double p95_run_ns = 0.0;
    double min_ns = 0.0;
    double max_ns = 0.0;
    double bytes_per_op = 0.0;
    double allocs_per_op = 0.0;
    double frame_allocs_per_op = 0.0;
    double mount_ops_per_op = 0.0;
    double relayout_per_op = 0.0;
    double composite_ops_per_op = 0.0;
};

struct StepCounters {
    uint64_t mount_ops = 0;
    uint64_t relayout_nodes = 0;
    uint64_t composite_ops = 0;
    uint64_t frame_allocs = 0;
};

double median_of(std::vector<double> values) {
    check(!values.empty(), "empty sample vector");
    std::ranges::sort(values);
    return values[values.size() / 2];
}

double p95_of(std::vector<double> values) {
    check(!values.empty(), "empty sample vector");
    std::ranges::sort(values);
    const size_t idx = std::min(
        values.size() - 1,
        static_cast<size_t>(std::ceil(0.95 * static_cast<double>(values.size())) - 1.0));
    return values[idx];
}

template <typename StepFn>
BenchMetrics run_step_bench(const Options& opt, std::string_view suite, std::string_view name,
                            StepFn&& step) {
    size_t seq = 0;
    StepCounters dummy{};
    for (size_t i = 0; i < 8; ++i) step(seq++, dummy);

    size_t batch_ops = 1;
    for (;;) {
        const auto t0 = Clock::now();
        for (size_t i = 0; i < batch_ops; ++i) step(seq++, dummy);
        const double elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (elapsed_ms >= std::min(10.0, opt.benchtime_ms * 0.25) || batch_ops >= (1u << 18)) {
            const double per_op_ms = std::max(elapsed_ms / static_cast<double>(batch_ops), 1e-6);
            batch_ops = std::clamp<size_t>(
                static_cast<size_t>(std::ceil(opt.benchtime_ms / per_op_ms)),
                size_t{4}, size_t{200'000});
            break;
        }
        batch_ops *= 4;
    }

    std::vector<double> ns_samples;
    std::vector<double> bytes_samples;
    std::vector<double> allocs_samples;
    std::vector<double> frame_alloc_samples;
    std::vector<double> mount_op_samples;
    std::vector<double> relayout_samples;
    std::vector<double> composite_samples;
    ns_samples.reserve(opt.runs);

    for (size_t r = 0; r < opt.runs; ++r) {
        StepCounters counters{};
        g_alloc_count = 0;
        g_alloc_bytes = 0;
        g_track_allocs = true;
        const auto t0 = Clock::now();
        for (size_t i = 0; i < batch_ops; ++i) {
            step(seq++, counters);
        }
        const auto t1 = Clock::now();
        g_track_allocs = false;

        const double denom = static_cast<double>(batch_ops);
        const double ns_per_op =
            std::chrono::duration<double, std::nano>(t1 - t0).count() / denom;
        ns_samples.push_back(ns_per_op);
        bytes_samples.push_back(static_cast<double>(g_alloc_bytes) / denom);
        allocs_samples.push_back(static_cast<double>(g_alloc_count) / denom);
        frame_alloc_samples.push_back(static_cast<double>(counters.frame_allocs) / denom);
        mount_op_samples.push_back(static_cast<double>(counters.mount_ops) / denom);
        relayout_samples.push_back(static_cast<double>(counters.relayout_nodes) / denom);
        composite_samples.push_back(static_cast<double>(counters.composite_ops) / denom);
    }

    auto sorted = ns_samples;
    std::ranges::sort(sorted);
    return BenchMetrics{
        .suite = std::string(suite),
        .name = std::string(name),
        .runs = opt.runs,
        .ops_per_run = batch_ops,
        .median_ns = median_of(ns_samples),
        .p95_run_ns = p95_of(ns_samples),
        .min_ns = sorted.front(),
        .max_ns = sorted.back(),
        .bytes_per_op = median_of(bytes_samples),
        .allocs_per_op = median_of(allocs_samples),
        .frame_allocs_per_op = median_of(frame_alloc_samples),
        .mount_ops_per_op = median_of(mount_op_samples),
        .relayout_per_op = median_of(relayout_samples),
        .composite_ops_per_op = median_of(composite_samples),
    };
}

inline void add_sim_counters(const SimWindow& sim, StepCounters& out) noexcept {
    out.mount_ops += sim.last_commit_mount_ops();
    out.relayout_nodes += sim.last_commit_relayout_nodes();
    out.composite_ops += sim.last_commit_composite_ops();
    out.frame_allocs += sim.frame_heap_allocs();
}

// Exact deterministic text & cell generators ported verbatim from egoist/mygo/benchmarks/mygo/main.go.
constexpr std::array<std::string_view, 32> kMyGoWordList = {
    "window", "button", "layout", "render", "scroll", "update", "shadow", "cursor",
    "memory", "thread", "signal", "bitmap", "stroke", "column", "editor", "kernel",
    "packet", "vector", "syntax", "buffer", "format", "cipher", "socket", "module",
    "branch", "commit", "server", "client", "screen", "pointer", "display", "palette",
};

std::string mygo_words(uint32_t seed, size_t count) {
    uint32_t x = seed;
    std::string out;
    out.reserve(count * 7);
    for (size_t i = 0; i < count; ++i) {
        x = x * 1103515245u + 12345u;
        if (i > 0) out.push_back(' ');
        out.append(kMyGoWordList[(x >> 16) % kMyGoWordList.size()]);
    }
    return out;
}

std::string_view format_cents(char (&buf)[16], uint32_t scaled_cents) noexcept {
    const uint32_t whole = scaled_cents / 100u;
    const uint32_t frac = scaled_cents % 100u;
    char* p = buf;
    auto res = std::to_chars(p, p + 10, whole);
    p = res.ptr;
    *p++ = '.';
    *p++ = static_cast<char>('0' + (frac / 10u));
    *p++ = static_cast<char>('0' + (frac % 10u));
    return std::string_view(buf, static_cast<size_t>(p - buf));
}

// ============================================================================
// Suite 1: egoist/mygo/ui/framecost_bench_test.go (liveRows: 1,000 / 3,000 rows)
// ============================================================================
struct LiveRowsFixture {
    SimWindow sim{{800, 600}};
    NodeId root = kNoNode;
    NodeId search_input = kNoNode;
    NodeId scroll = kNoNode;
    SignalId query_sig = 0;
    std::vector<SignalId> label_sigs;
    std::vector<NodeId> buttons;
    uint64_t hover_transitions = 0;

    explicit LiveRowsFixture(size_t n, bool attach_hover_handlers = true) {
        label_sigs.reserve(n);
        buttons.reserve(n);
        query_sig = sim.create_signal({CodecId::GermanString24, 0, ""});

        root = sim.create_node(kNoNode, {
            .primitive = PrimitiveKind::View,
            .style = {.width = 800, .height = 600, .direction = Direction::Column},
        });
        search_input = sim.create_node(root, {
            .primitive = PrimitiveKind::Input,
            .style = {.width = 800, .height = 32, .padding = {4, 8, 4, 8}},
            .role = Role::TextBox,
            .name = "Search",
        });
        sim.on(search_input, EventKind::Input, [this](SimWindow& w, const SimEvent& ev) {
            w.set_signal(query_sig, {CodecId::GermanString24, 0, std::string(ev.text)});
        });

        scroll = sim.create_node(root, {
            .primitive = PrimitiveKind::Scroll,
            .style = {.width = 800, .height = 568, .direction = Direction::Column},
        });

        constexpr uint32_t kButtonIdleBg = 0xe2e8f0ffu;
        constexpr uint32_t kButtonHoverBg = 0xcbd5e1ffu;

        for (size_t i = 0; i < n; ++i) {
            std::string initial = "Row " + std::to_string(i);
            const SignalId sig = sim.create_signal({CodecId::GermanString24, 0, initial});
            label_sigs.push_back(sig);

            const NodeId row = sim.create_node(scroll, {
                .primitive = PrimitiveKind::View,
                .style = {
                    .width = 800,
                    .height = 36,
                    .gap = 8,
                    .padding = {4, 8, 4, 8},
                    .direction = Direction::Row,
                    .align = Align::Center,
                },
            });
            const NodeId label = sim.create_node(row, {
                .primitive = PrimitiveKind::Text,
                .style = {.height = 28, .flex = 1},
                .text = std::move(initial),
            });
            sim.bind_signal(label, PropertyId::Text, sig);

            const NodeId btn = sim.create_node(row, {
                .primitive = PrimitiveKind::Text,
                .style = {
                    .width = 64,
                    .height = 28,
                    .paint = {.bg = kButtonIdleBg, .color = 0x0f172affu, .radius = 4},
                },
                .role = Role::Button,
                .name = "Open",
                .text = "Open",
            });
            if (attach_hover_handlers) {
                sim.on_input_event(btn, [this, kButtonIdleBg, kButtonHoverBg](
                                            SimWindow& w, NodeId id, const InputEvent& ev) {
                    const auto* ptr = std::get_if<PointerEvent>(&ev);
                    if (!ptr) return false;
                    if (ptr->kind == PointerKind::Enter) {
                        w.set_property(id, PropertyId::Bg, {CodecId::U32, kButtonHoverBg, {}});
                        ++hover_transitions;
                        return true;
                    }
                    if (ptr->kind == PointerKind::Leave) {
                        w.set_property(id, PropertyId::Bg, {CodecId::U32, kButtonIdleBg, {}});
                        ++hover_transitions;
                        return true;
                    }
                    return false;
                });
            }
            buttons.push_back(btn);
        }
        (void)sim.commit();
    }
};

BenchMetrics bench_rows3000_mount(const Options& opt) {
    { LiveRowsFixture warm(3000); }

    std::vector<double> ns_samples, bytes_samples, allocs_samples, mount_ops_samples, relayout_samples;
    for (size_t r = 0; r < opt.mount_runs; ++r) {
        g_alloc_count = 0;
        g_alloc_bytes = 0;
        g_track_allocs = true;
        const auto t0 = Clock::now();
        LiveRowsFixture fixture(3000);
        const auto t1 = Clock::now();
        g_track_allocs = false;

        ns_samples.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
        bytes_samples.push_back(static_cast<double>(g_alloc_bytes));
        allocs_samples.push_back(static_cast<double>(g_alloc_count));
        mount_ops_samples.push_back(static_cast<double>(fixture.sim.last_commit_mount_ops()));
        relayout_samples.push_back(static_cast<double>(fixture.sim.last_commit_relayout_nodes()));
    }
    auto sorted = ns_samples;
    std::ranges::sort(sorted);
    return BenchMetrics{
        .suite = "framecost",
        .name = "Rows3000Mount",
        .runs = opt.mount_runs,
        .ops_per_run = 1,
        .median_ns = median_of(ns_samples),
        .p95_run_ns = p95_of(ns_samples),
        .min_ns = sorted.front(),
        .max_ns = sorted.back(),
        .bytes_per_op = median_of(bytes_samples),
        .allocs_per_op = median_of(allocs_samples),
        .frame_allocs_per_op = 0.0,
        .mount_ops_per_op = median_of(mount_ops_samples),
        .relayout_per_op = median_of(relayout_samples),
        .composite_ops_per_op = 0.0,
    };
}

BenchMetrics bench_rows_change(const Options& opt, size_t n, std::string_view name) {
    LiveRowsFixture fixture(n, false);
    const SignalId target = fixture.label_sigs[n / 2];
    static constexpr std::array<std::string_view, 2> kLabels = {"Changed 0", "Changed 1"};
    return run_step_bench(opt, "framecost", name, [&](size_t i, StepCounters& c) {
        fixture.sim.set_signal(target, {CodecId::GermanString24, 0, std::string(kLabels[i & 1u])});
        const auto batch = fixture.sim.commit();
        check(batch.size() != 0, "RowsChange produced empty MountBatch");
        add_sim_counters(fixture.sim, c);
    });
}

BenchMetrics bench_rows3000_update_only(const Options& opt) {
    LiveRowsFixture fixture(3000, false);
    const SignalId target = fixture.label_sigs[1500];
    static constexpr std::array<std::string_view, 2> kLabels = {"Changed 0", "Changed 1"};
    return run_step_bench(opt, "framecost", "Rows3000UpdateOnly", [&](size_t i, StepCounters&) {
        fixture.sim.set_signal(target, {CodecId::GermanString24, 0, std::string(kLabels[i & 1u])});
    });
}

BenchMetrics bench_rows3000_hover(const Options& opt) {
    LiveRowsFixture fixture(3000, true);
    (void)fixture.sim.pointer_event({.kind = PointerKind::Move, .x = 760.0f, .y = 50.0f + 36.0f * 4.0f});
    const uint64_t before_transitions = fixture.hover_transitions;
    auto res = run_step_bench(opt, "framecost", "Rows3000Hover", [&](size_t i, StepCounters& c) {
        const float y = 50.0f + 36.0f * static_cast<float>(i % 5u);
        (void)fixture.sim.pointer_event({.kind = PointerKind::Move, .x = 760.0f, .y = y});
        add_sim_counters(fixture.sim, c);
    });
    check(fixture.hover_transitions > before_transitions + 10, "Rows3000Hover missed buttons");
    return res;
}

BenchMetrics bench_rows3000_type(const Options& opt) {
    LiveRowsFixture fixture(3000, false);
    return run_step_bench(opt, "framecost", "Rows3000Type", [&](size_t i, StepCounters& c) {
        fixture.sim.input_text(fixture.search_input, (i & 1u) == 0 ? "a" : "");
        add_sim_counters(fixture.sim, c);
    });
}

// ============================================================================
// Suite 2: egoist/mygo/ui/animated_bench_test.go (1,000 boxes moving per frame)
// ============================================================================
BenchMetrics bench_live_pose_1000(const Options& opt) {
    SimWindow sim({800, 600});
    const NodeId grid = sim.create_node(kNoNode, {
        .primitive = PrimitiveKind::View,
        .style = {
            .width = 800,
            .height = 600,
            .gap = 2,
            .display = Display::Flex,
            .flex_wrap = FlexWrap::Wrap,
            .direction = Direction::Row,
            .align = Align::Start,
        },
    });
    std::vector<NodeId> boxes;
    boxes.reserve(1000);
    Style box_style{
        .width = 20,
        .height = 20,
        .paint = {.bg = 0x3b82f6ffu},
    };
    for (size_t i = 0; i < 1000; ++i) {
        boxes.push_back(sim.create_node(grid, {
            .primitive = PrimitiveKind::View,
            .style = box_style,
        }));
    }
    (void)sim.commit();

    return run_step_bench(opt, "animated", "LivePose1000", [&](size_t i, StepCounters& c) {
        const size_t tick = (i % 119u) + 1u;
        Style moved = box_style;
        moved.composite.tx = 100.0f * (static_cast<float>(tick) / 120.0f);
        if (moved.composite.tx == sim.layout().node(boxes[0]).style.composite.tx) moved.composite.tx += 0.5f;
        for (const NodeId id : boxes) {
            sim.set_style(id, moved);
        }
        const auto batch = sim.commit();
        check(sim.last_commit_relayout_nodes() == 0, "LivePose1000 triggered relayout");
        check(batch.size() == 1000, "LivePose1000 expected 1000 composite ops");
        add_sim_counters(sim, c);
    });
}

// ============================================================================
// Suite 3: egoist/mygo/ui/list_bench_test.go (1,000,000-row virtualized list)
// ============================================================================
class MillionRowSource final : public TableDataSource {
public:
    explicit MillionRowSource(size_t rows = 1'000'000) : rows_(rows) {}
    [[nodiscard]] size_t row_count() const override { return rows_; }
    [[nodiscard]] TableRowKey row_key(size_t row) const override { return row; }
    [[nodiscard]] std::string cell(size_t row, size_t column) const override {
        if (column == 0) {
            char buf[32] = "Row ";
            auto res = std::to_chars(buf + 4, buf + sizeof(buf), row);
            return std::string(buf, static_cast<size_t>(res.ptr - buf));
        }
        return "Open";
    }

private:
    size_t rows_;
};

std::vector<TableColumn> million_columns() {
    return {
        {.title = "Label", .width = 720.0f, .sortable = false},
        {.title = "Action", .width = 80.0f, .sortable = false},
    };
}

BenchMetrics bench_list_1m_mount(const Options& opt) {
    MillionRowSource source(1'000'000);
    {
        SimWindow warm({800, 600});
        DataTable table(warm, kNoNode, source, million_columns(), {800, 600}, 32.0f, 32.0f);
        table.select(0);
        (void)warm.commit();
    }

    std::vector<double> ns_samples, bytes_samples, allocs_samples, mount_ops_samples, relayout_samples;
    for (size_t r = 0; r < opt.mount_runs; ++r) {
        g_alloc_count = 0;
        g_alloc_bytes = 0;
        g_track_allocs = true;
        const auto t0 = Clock::now();
        SimWindow sim({800, 600});
        DataTable table(sim, kNoNode, source, million_columns(), {800, 600}, 32.0f, 32.0f);
        table.select(0);
        (void)sim.commit();
        const auto t1 = Clock::now();
        g_track_allocs = false;

        ns_samples.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
        bytes_samples.push_back(static_cast<double>(g_alloc_bytes));
        allocs_samples.push_back(static_cast<double>(g_alloc_count));
        mount_ops_samples.push_back(static_cast<double>(sim.last_commit_mount_ops()));
        relayout_samples.push_back(static_cast<double>(sim.last_commit_relayout_nodes()));
    }
    auto sorted = ns_samples;
    std::ranges::sort(sorted);
    return BenchMetrics{
        .suite = "list1m",
        .name = "List1MMount",
        .runs = opt.mount_runs,
        .ops_per_run = 1,
        .median_ns = median_of(ns_samples),
        .p95_run_ns = p95_of(ns_samples),
        .min_ns = sorted.front(),
        .max_ns = sorted.back(),
        .bytes_per_op = median_of(bytes_samples),
        .allocs_per_op = median_of(allocs_samples),
        .frame_allocs_per_op = 0.0,
        .mount_ops_per_op = median_of(mount_ops_samples),
        .relayout_per_op = median_of(relayout_samples),
        .composite_ops_per_op = 0.0,
    };
}

BenchMetrics bench_list_1m_scroll(const Options& opt) {
    MillionRowSource source(1'000'000);
    SimWindow sim({800, 600});
    DataTable table(sim, kNoNode, source, million_columns(), {800, 600}, 32.0f, 32.0f);
    table.select(0);
    (void)sim.commit();

    double scroll_y = 0.0;
    return run_step_bench(opt, "list1m", "List1MScroll", [&](size_t i, StepCounters& c) {
        const double dy = (i % 40u) < 20u ? 64.0 : -64.0;
        scroll_y = std::max(0.0, scroll_y + dy);
        table.scroll_to(0.0, scroll_y);
        (void)sim.commit();
        add_sim_counters(sim, c);
    });
}

BenchMetrics bench_list_1m_jump(const Options& opt) {
    MillionRowSource source(1'000'000);
    SimWindow sim({800, 600});
    DataTable table(sim, kNoNode, source, million_columns(), {800, 600}, 32.0f, 32.0f);
    table.select(0);
    (void)sim.commit();

    return run_step_bench(opt, "list1m", "List1MJump", [&](size_t i, StepCounters& c) {
        table.scroll_to(0.0, (i & 1u) == 0 ? 10'000'000.0 : 0.0);
        (void)sim.commit();
        add_sim_counters(sim, c);
    });
}

BenchMetrics bench_list_1m_select(const Options& opt) {
    MillionRowSource source(1'000'000);
    SimWindow sim({800, 600});
    DataTable table(sim, kNoNode, source, million_columns(), {800, 600}, 32.0f, 32.0f);
    size_t selected_row = 3;
    table.select(selected_row);
    (void)sim.commit();

    return run_step_bench(opt, "list1m", "List1MSelect", [&](size_t i, StepCounters& c) {
        if ((i % 20u) < 10u) ++selected_row;
        else --selected_row;
        table.select(selected_row);
        (void)sim.commit();
        add_sim_counters(sim, c);
    });
}

// ============================================================================
// Suite 4: egoist/mygo/ui/diffscene_bench_test.go (200 commits + 400 diff lines)
// ============================================================================
class CommitHistorySource final : public TableDataSource {
public:
    CommitHistorySource() {
        static constexpr std::array<std::string_view, 13> kWords = {
            "fix", "the", "list", "scroll", "when", "rows", "change",
            "height", "and", "keep", "focus", "on", "row",
        };
        static constexpr std::array<std::string_view, 3> kAuthors = {
            "Ada Lovelace", "Alan Turing", "Grace Hopper",
        };
        commits_.reserve(200);
        for (size_t i = 0; i < 200; ++i) {
            char sha[16]{};
            std::snprintf(sha, sizeof(sha), "%07zx", i * 7919u);
            std::string subject;
            for (size_t j = 0; j < 4u + (i % 7u); ++j) {
                subject.append(kWords[(i * 3u + j) % kWords.size()]);
                subject.push_back(' ');
            }
            commits_.push_back({
                std::string(sha),
                std::move(subject),
                std::string(kAuthors[i % 3u]) + " · " + std::to_string(i + 1) + "d ago",
            });
        }
    }

    [[nodiscard]] size_t row_count() const override { return commits_.size(); }
    [[nodiscard]] TableRowKey row_key(size_t row) const override { return row; }
    [[nodiscard]] std::string cell(size_t row, size_t column) const override {
        const auto& c = commits_[row];
        if (column == 0) return c.sha;
        if (column == 1) return c.subject;
        return c.meta;
    }
    void cell_into(size_t row, size_t column, std::string& out) const override {
        const auto& c = commits_[row];
        if (column == 0) out.assign(c.sha);
        else if (column == 1) out.assign(c.subject);
        else out.assign(c.meta);
    }

private:
    struct Entry {
        std::string sha;
        std::string subject;
        std::string meta;
    };
    std::vector<Entry> commits_;
};

DiffModel build_mygo_diff_model() {
    static constexpr std::array<std::string_view, 17> kTokens = {
        "func", " ", "(w", " *window)", " diffRow", "(c", " *ui.Context,",
        " pal", " *palette,", " i", " int)", " {", "\t", "return", " nil", "//", " comment",
    };
    std::string before_doc;
    std::string after_doc;
    before_doc.reserve(32'768);
    after_doc.reserve(32'768);
    for (size_t i = 0; i < 400; ++i) {
        std::string line;
        for (size_t j = 0; j < 5u + (i % 16u); ++j) {
            line.append(kTokens[(i + j) % kTokens.size()]);
        }
        line.push_back('\n');
        const size_t kind = i % 3u;
        if (kind == 0) {
            before_doc.append(line);
            after_doc.append(line);
        } else if (kind == 1) {
            after_doc.append(line);
        } else {
            before_doc.append(line);
        }
    }
    return DiffModel(before_doc, after_doc, 400);
}

struct DiffSceneFixture {
    CommitHistorySource history_source;
    DiffModel diff_model = build_mygo_diff_model();
    SimWindow sim{{1280, 800}};
    NodeId root = kNoNode;
    NodeId left_pane = kNoNode;
    NodeId right_pane = kNoNode;
    std::unique_ptr<DataTable> history;
    std::unique_ptr<DiffView> diff;
    double scroll_y = 0.0;
    bool down = true;

    DiffSceneFixture() {
        root = sim.create_node(kNoNode, {
            .primitive = PrimitiveKind::View,
            .style = {.width = 1280, .height = 800, .direction = Direction::Row},
        });
        left_pane = sim.create_node(root, {
            .primitive = PrimitiveKind::View,
            .style = {.width = 300, .height = 800},
        });
        right_pane = sim.create_node(root, {
            .primitive = PrimitiveKind::View,
            .style = {.width = 980, .height = 800},
        });
        history = std::make_unique<DataTable>(
            sim, left_pane, history_source,
            std::vector<TableColumn>{
                {.title = "SHA", .width = 64.0f, .sortable = false},
                {.title = "Subject", .width = 156.0f, .sortable = false},
                {.title = "Author", .width = 80.0f, .sortable = false},
            },
            Viewport{300, 800}, 36.0f, 28.0f);
        diff = std::make_unique<DiffView>(
            sim, right_pane, Viewport{980, 800}, diff_model, DiffMode::Unified, 20.0f);
        (void)sim.commit();
        for (size_t i = 0; i < 200; ++i) step_scroll();
    }

    void step_scroll() {
        const auto vis = history->visible_rows();
        if (vis.end >= 199) down = false;
        else if (vis.begin == 0) down = true;
        scroll_y = std::clamp(scroll_y + (down ? 40.0 : -40.0), 0.0, 200.0 * 36.0 - 772.0);
        history->scroll_to(0.0, scroll_y);
        (void)sim.commit();
    }
};

BenchMetrics bench_diff_steady(const Options& opt) {
    DiffSceneFixture fixture;
    return run_step_bench(opt, "diffscene", "DiffSteady", [&](size_t, StepCounters& c) {
        const auto batch = fixture.sim.commit();
        check(batch.size() == 0, "DiffSteady expected 0 ops when idle");
        add_sim_counters(fixture.sim, c);
    });
}

BenchMetrics bench_diff_scroll(const Options& opt) {
    DiffSceneFixture fixture;
    return run_step_bench(opt, "diffscene", "DiffScroll", [&](size_t, StepCounters& c) {
        fixture.step_scroll();
        add_sim_counters(fixture.sim, c);
    });
}

// ============================================================================
// Suite 5: egoist/mygo/benchmarks/mygo/main.go & ui/stress_bench_test.go scenes
// ============================================================================
class LogList100kSource final : public TableDataSource {
public:
    LogList100kSource() {
        subtitles_.reserve(1024);
        for (uint32_t i = 0; i < 1024; ++i) {
            subtitles_.push_back(mygo_words(i + 1u, 6));
        }
    }
    [[nodiscard]] size_t row_count() const override { return 100'000; }
    [[nodiscard]] TableRowKey row_key(size_t row) const override { return row; }
    [[nodiscard]] std::string cell(size_t row, size_t column) const override {
        if (column == 0) {
            char buf[32] = "Item ";
            auto res = std::to_chars(buf + 5, buf + sizeof(buf), row);
            return std::string(buf, static_cast<size_t>(res.ptr - buf));
        }
        if (column == 1) {
            return subtitles_[row & 1023u];
        }
        char buf[16]{};
        const auto scaled = static_cast<uint32_t>((row * 7919u) % 100'000u);
        return std::string(format_cents(buf, scaled));
    }
    void cell_into(size_t row, size_t column, std::string& out) const override {
        if (column == 0) {
            char buf[32] = "Item ";
            auto res = std::to_chars(buf + 5, buf + sizeof(buf), row);
            out.assign(buf, static_cast<size_t>(res.ptr - buf));
            return;
        }
        if (column == 1) {
            out.assign(subtitles_[row & 1023u]);
            return;
        }
        char buf[16]{};
        const auto scaled = static_cast<uint32_t>((row * 7919u) % 100'000u);
        out.assign(format_cents(buf, scaled));
    }

private:
    std::vector<std::string> subtitles_;
};

BenchMetrics bench_scene_list_100k(const Options& opt) {
    LogList100kSource source;
    SimWindow sim({800, 600});
    DataTable table(
        sim, kNoNode, source,
        std::vector<TableColumn>{
            {.title = "Item", .width = 140.0f, .sortable = false},
            {.title = "Summary", .width = 540.0f, .sortable = false},
            {.title = "Value", .width = 120.0f, .sortable = false},
        },
        Viewport{800, 600}, 40.0f, 24.0f);
    (void)sim.commit();

    double scroll_y = 0.0;
    constexpr double kMaxScroll = 100'000.0 * 40.0 - 600.0;
    return run_step_bench(opt, "scenes", "SceneList100k", [&](size_t, StepCounters& c) {
        scroll_y += 8.0;
        if (scroll_y >= kMaxScroll) scroll_y = 0.0;
        table.scroll_to(0.0, scroll_y);
        (void)sim.commit();
        add_sim_counters(sim, c);
    });
}

BenchMetrics bench_scene_grid_600(const Options& opt) {
    SimWindow sim({800, 600});
    const NodeId root = sim.create_node(kNoNode, {
        .primitive = PrimitiveKind::View,
        .style = {.width = 800, .height = 600, .direction = Direction::Column},
    });
    struct CellNodes {
        NodeId box;
        NodeId text;
        uint32_t last_bg;
    };
    std::array<CellNodes, 600> cells{};
    static constexpr uint32_t kLowBg = 0xf6c9c4ffu;
    static constexpr uint32_t kMidBg = 0xf4e8b8ffu;
    static constexpr uint32_t kHighBg = 0xc6e9c8ffu;
    const auto pick_bg = [](uint32_t scaled_cents) noexcept -> uint32_t {
        if (scaled_cents < 33'300u) return kLowBg;
        if (scaled_cents < 66'600u) return kMidBg;
        return kHighBg;
    };

    char buf[16]{};
    for (size_t r = 0; r < 30; ++r) {
        const NodeId row = sim.create_node(root, {
            .primitive = PrimitiveKind::View,
            .style = {.width = 800, .height = 20, .direction = Direction::Row},
        });
        for (size_t col = 0; col < 20; ++col) {
            const size_t idx = r * 20 + col;
            const auto scaled = static_cast<uint32_t>((idx * 7919u) % 100'000u);
            const uint32_t bg = pick_bg(scaled);
            const NodeId box = sim.create_node(row, {
                .primitive = PrimitiveKind::View,
                .style = {
                    .width = 40,
                    .height = 20,
                    .align = Align::Center,
                    .justify = Justify::Center,
                    .paint = {.bg = bg},
                },
            });
            const NodeId txt = sim.create_node(box, {
                .primitive = PrimitiveKind::Text,
                .style = {
                    .width = 40,
                    .height = 20,
                    .font_size = 11,
                    .font_variant_numeric = FontVariantNumeric::TabularNums,
                    .paint = {.color = 0x101010ffu},
                },
                .text = std::string(format_cents(buf, scaled)),
            });
            cells[idx] = {box, txt, bg};
        }
    }
    (void)sim.commit();

    return run_step_bench(opt, "scenes", "SceneGrid600", [&](size_t frame_idx, StepCounters& c) {
        const size_t f = frame_idx + 1;
        for (size_t i = 0; i < 600; ++i) {
            const auto scaled = static_cast<uint32_t>((i * 7919u + f * 31u) % 100'000u);
            const uint32_t bg = pick_bg(scaled);
            if (bg != cells[i].last_bg) {
                cells[i].last_bg = bg;
                sim.set_property(cells[i].box, PropertyId::Bg, {CodecId::U32, bg, {}});
            }
            sim.set_text(cells[i].text, format_cents(buf, scaled));
        }
        const auto batch = sim.commit();
        check(batch.size() != 0, "SceneGrid600 produced empty batch");
        add_sim_counters(sim, c);
    });
}

BenchMetrics bench_scene_document_40(const Options& opt) {
    SimWindow sim({800, 600});
    const NodeId scroll = sim.create_node(kNoNode, {
        .primitive = PrimitiveKind::Scroll,
        .style = {.width = 800, .height = 600, .direction = Direction::Column},
    });
    Style col_style{
        .width = 600,
        .gap = 8,
        .padding = Edges::all(12),
        .direction = Direction::Column,
    };
    const NodeId column = sim.create_node(scroll, {
        .primitive = PrimitiveKind::View,
        .style = col_style,
    });
    for (uint32_t i = 0; i < 40; ++i) {
        (void)sim.create_node(column, {
            .primitive = PrimitiveKind::Text,
            .style = {.font_size = 13},
            .text = mygo_words(i + 1u, 70),
        });
    }
    (void)sim.commit();

    return run_step_bench(opt, "scenes", "SceneDocument40", [&](size_t frame_idx, StepCounters& c) {
        const double angle = static_cast<double>(frame_idx + 1) / 30.0;
        Style next = col_style;
        next.width = static_cast<float>(std::round(600.0 + 150.0 * std::sin(angle)));
        if (next.width == sim.layout().node(column).style.width) {
            next.width += (frame_idx & 1u) ? 1.0f : -1.0f;
        }
        sim.set_style(column, next);
        (void)sim.commit();
        add_sim_counters(sim, c);
    });
}

BenchMetrics bench_stress_translated_column_1000(const Options& opt) {
    SimWindow sim({900, 640});
    const NodeId clip = sim.create_node(kNoNode, {
        .primitive = PrimitiveKind::Scroll,
        .style = {.width = 900, .height = 640, .direction = Direction::Column},
    });
    Style col_style{
        .width = 900,
        .height = 28.0f * 1000.0f,
        .direction = Direction::Column,
    };
    const NodeId col = sim.create_node(clip, {
        .primitive = PrimitiveKind::View,
        .style = col_style,
    });
    for (size_t i = 0; i < 1000; ++i) {
        const NodeId row = sim.create_node(col, {
            .primitive = PrimitiveKind::View,
            .style = {
                .width = 900,
                .height = 28,
                .gap = 8,
                .padding = {0, 12, 0, 12},
                .direction = Direction::Row,
                .align = Align::Center,
            },
        });
        (void)sim.create_node(row, {
            .primitive = PrimitiveKind::Text,
            .style = {.height = 20, .flex = 1},
            .text = "Row " + std::to_string(i),
        });
        (void)sim.create_node(row, {
            .primitive = PrimitiveKind::Text,
            .style = {.width = 48, .height = 20, .paint = {.color = 0x6e6e78ffu}},
            .text = "detail",
        });
    }
    (void)sim.commit();

    return run_step_bench(opt, "stress", "StressTranslatedColumn1000", [&](size_t frame_idx, StepCounters& c) {
        Style next = col_style;
        next.composite.ty = -static_cast<float>((frame_idx + 1) % 2000u) * 3.0f;
        if (next.composite.ty == sim.layout().node(col).style.composite.ty) next.composite.ty -= 3.0f;
        sim.set_style(col, next);
        const auto batch = sim.commit();
        check(sim.last_commit_relayout_nodes() == 0, "TranslatedColumn1000 triggered relayout");
        check(batch.size() == 1, "TranslatedColumn1000 expected 1 composite op");
        add_sim_counters(sim, c);
    });
}

void print_json(const Options& opt, const std::vector<BenchMetrics>& results) {
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "{\"schema\":\"kova.ui.bench.mygo_compare.v1\""
              << ",\"runs\":" << opt.runs
              << ",\"benchtime_ms\":" << opt.benchtime_ms
              << ",\"benchmarks\":[";
    for (size_t i = 0; i < results.size(); ++i) {
        const auto& b = results[i];
        if (i > 0) std::cout << ',';
        std::cout << "{\"suite\":\"" << b.suite << "\""
                  << ",\"name\":\"" << b.name << "\""
                  << ",\"runs\":" << b.runs
                  << ",\"ops_per_run\":" << b.ops_per_run
                  << ",\"median_ns\":" << b.median_ns
                  << ",\"median_us\":" << (b.median_ns / 1000.0)
                  << ",\"p95_run_ns\":" << b.p95_run_ns
                  << ",\"min_ns\":" << b.min_ns
                  << ",\"max_ns\":" << b.max_ns
                  << ",\"bytes_per_op\":" << b.bytes_per_op
                  << ",\"allocs_per_op\":" << b.allocs_per_op
                  << ",\"frame_allocs_per_op\":" << b.frame_allocs_per_op
                  << ",\"mount_ops_per_op\":" << b.mount_ops_per_op
                  << ",\"relayout_per_op\":" << b.relayout_per_op
                  << ",\"composite_ops_per_op\":" << b.composite_ops_per_op
                  << '}';
    }
    std::cout << "]}\n";
}

void print_table(const std::vector<BenchMetrics>& results) {
    std::cout << std::left << std::setw(28) << "Benchmark"
              << std::right << std::setw(13) << "Median (us)"
              << std::setw(14) << "Median (ns)"
              << std::setw(12) << "B/op"
              << std::setw(11) << "allocs/op"
              << std::setw(12) << "mount/op"
              << std::setw(12) << "relayout/op" << '\n';
    for (const auto& b : results) {
        std::cout << std::left << std::setw(28) << b.name
                  << std::right << std::fixed << std::setprecision(3)
                  << std::setw(13) << (b.median_ns / 1000.0)
                  << std::setprecision(1)
                  << std::setw(14) << b.median_ns
                  << std::setw(12) << b.bytes_per_op
                  << std::setprecision(2)
                  << std::setw(11) << b.allocs_per_op
                  << std::setprecision(1)
                  << std::setw(12) << b.mount_ops_per_op
                  << std::setw(12) << b.relayout_per_op << '\n';
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        const Options opt = parse_options(argc, argv);
        struct Entry {
            std::string_view name;
            BenchMetrics (*fn)(const Options&);
        };
        const std::array<Entry, 17> entries = {{
            {"Rows3000Mount", bench_rows3000_mount},
            {"Rows1000Change", [](const Options& o) { return bench_rows_change(o, 1000, "Rows1000Change"); }},
            {"Rows3000Change", [](const Options& o) { return bench_rows_change(o, 3000, "Rows3000Change"); }},
            {"Rows3000UpdateOnly", bench_rows3000_update_only},
            {"Rows3000Hover", bench_rows3000_hover},
            {"Rows3000Type", bench_rows3000_type},
            {"LivePose1000", bench_live_pose_1000},
            {"List1MMount", bench_list_1m_mount},
            {"List1MScroll", bench_list_1m_scroll},
            {"List1MJump", bench_list_1m_jump},
            {"List1MSelect", bench_list_1m_select},
            {"DiffSteady", bench_diff_steady},
            {"DiffScroll", bench_diff_scroll},
            {"SceneList100k", bench_scene_list_100k},
            {"SceneGrid600", bench_scene_grid_600},
            {"SceneDocument40", bench_scene_document_40},
            {"StressTranslatedColumn1000", bench_stress_translated_column_1000},
        }};

        std::vector<BenchMetrics> results;
        results.reserve(entries.size());
        for (const auto& entry : entries) {
            if (!opt.filter.empty() && entry.name.find(opt.filter) == std::string_view::npos)
                continue;
            results.push_back(entry.fn(opt));
        }

        if (opt.json) print_json(opt, results);
        else print_table(results);
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "kova_ui_mygo_bench error: " << ex.what() << '\n';
        return 1;
    }
}
