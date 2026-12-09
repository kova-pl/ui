#include "ui_run.hpp"

#include "kova/ui/sim_window.hpp"
#if KOVA_HAS_UI_TUI
#include "kova/ui_host/tui_host.hpp"
#endif
#include "ui_sim.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <system_error>
#include <tuple>

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace kova::ui_tool {
#if KOVA_HAS_UI_TUI
namespace {

using namespace ui;
using namespace ui_host;
using namespace view_backend;

constexpr int cell_width = 8, cell_height = 16;

struct Size {
    int columns = 80, rows = 24;
    bool operator==(const Size&) const = default;
    Viewport viewport() const { return {float(columns * cell_width), float(rows * cell_height)}; }
};

Size parse_size(std::string_view size) {
    const auto axis = [](std::string_view value) {
        int result = 0;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
        if (parsed.ec != std::errc{} || parsed.ptr != value.end() || result < 1 || result > CellGrid::max_extent)
            throw std::invalid_argument("invalid terminal size");
        return result;
    };
    const auto split = size.find('x');
    if (split == size.npos) throw std::invalid_argument("--size expects COLSxROWS");
    return {axis(size.substr(0, split)), axis(size.substr(split + 1))};
}

ShapedText measure_terminal_text(std::string_view text, uint32_t font, float size, float width) {
    auto metrics = CellGrid::measure(text, font, size, width / cell_width);
    metrics.w *= cell_width;
    metrics.h *= cell_height;
    return metrics;
}

Role component_role(std::string_view component) {
    if (component == "button" || component == "switch" || component == "checkbox" ||
        component == "select" || component == "collapsible") return Role::Button;
    if (component == "input" || component == "combobox") return Role::TextBox;
    if (component == "dialog" || component == "alert_dialog") return Role::Dialog;
    if (component == "list" || component == "listbox" || component == "tree") return Role::List;
    if (component == "option" || component == "tab") return Role::Option;
    if (component == "link") return Role::Link;
    return Role::None;
}

void mount(SimWindow& sim, const LoadedViews& views) {
    std::map<std::tuple<uint64_t, uint32_t, uint32_t>, Accessibility> semantics;
    for (const auto& record : views.records) {
        const auto& unit = record.unit;
        for (const auto& descriptor : unit.agent_descriptors) {
            const auto role = component_role(descriptor.component_kind);
            semantics.emplace(std::tuple{unit.view_id, descriptor.template_id, descriptor.structural_slot_id},
                              Accessibility{role, descriptor.label});
        }
    }
    HirHostBindings bindings;
    bindings.resolve_child = [&](const ChildViewImport& child) { return views.find(child.child_view_id); };
    bindings.accessibility = [semantics = std::move(semantics)](HirLocation location) {
        const auto it = semantics.find({location.view_id, location.template_id, location.structural_slot_id});
        return it == semantics.end() ? Accessibility{} : it->second;
    };
    // ViewHIR contains callback identities. Standalone preview has no linked
    // application controller, while embedders provide their own dispatch.
    bindings.dispatch_event = [](SimWindow&, const CallbackImport&, const SimEvent&) {};
    sim.mount_view_hir(views.entry().unit, std::move(bindings));
}

class Preview {
public:
    Preview(const LoadedViews& views, Size size)
        : size_(size), sim_(size.viewport(), measure_terminal_text, {cell_width, cell_height}),
          host_(size.columns, size.rows, {cell_width, cell_height}) {
        mount(sim_, views);
        host_.present(sim_.layout());
        host_.set_dispatch([this](NodeId id, TuiAction action, const TuiEvent& event, ChangeMeta) {
            return dispatch(id, action, event);
        });
    }

    bool feed(std::span<const TuiEvent> events) {
        for (const auto& event : events) {
            if (event.kind == TuiEventKind::Key && event.ctrl && !event.alt &&
                (event.text == "c" || event.text == "d")) return false;
            (void)host_.handle(event);
        }
        return true;
    }

    void resize(Size size) {
        if (size == size_) return;
        size_ = size;
        sim_.resize(size.viewport());
        (void)sim_.commit();
        host_.resize(size.columns, size.rows);
        host_.present(sim_.layout());
    }

    CellGrid frame() const { return host_.frame(); }
    void acknowledge_frame() { host_.acknowledge_frame(); }

private:
    bool dispatch(NodeId id, TuiAction action, const TuiEvent& event) {
        const auto& node = sim_.layout().node(id);
        if (action == TuiAction::Dismiss) {
            auto style = node.style;
            style.composite.opacity = 0;
            sim_.set_style(id, style);
            (void)sim_.commit();
        } else if (action == TuiAction::Activate) {
            if (!sim_.click_by_role(node.role, node.name)) return false;
        } else if (node.primitive == PrimitiveKind::Input &&
                   (action == TuiAction::Text || (action == TuiAction::Key && event.key == TuiKey::Backspace))) {
            auto text = node.text;
            if (action == TuiAction::Text) text += event.text;
            else text.resize(previous_tui_grapheme(text));
            sim_.input_text(id, text);
        } else return false;
        host_.present(sim_.layout());
        return true;
    }

    Size size_;
    SimWindow sim_;
    TuiNativeHost host_;
};

#ifndef _WIN32
volatile std::sig_atomic_t interrupted = 0;
void interrupt(int signal) { interrupted = signal; }

class Terminal {
public:
    static bool available() { return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO); }

    Terminal() {
        interrupted = 0;
        struct sigaction handler{};
        handler.sa_handler = interrupt;
        sigemptyset(&handler.sa_mask);
        for (const auto signal : signals_) {
            if (sigaction(signal, &handler, &handlers_[installed_]) != 0) {
                reset_handlers();
                throw std::system_error(errno, std::generic_category(), "install terminal signal handler");
            }
            ++installed_;
        }
        if (tcgetattr(STDIN_FILENO, &original_) != 0) {
            reset_handlers();
            throw std::system_error(errno, std::generic_category(), "read terminal mode");
        }
        auto mode = original_;
        cfmakeraw(&mode);
        if (tcsetattr(STDIN_FILENO, TCSANOW, &mode) != 0) {
            reset_handlers();
            throw std::system_error(errno, std::generic_category(), "set terminal raw mode");
        }
        std::cout << "\x1b[?1049h\x1b[?25l\x1b[?7l\x1b[?1000h\x1b[?1006h\x1b[?1004h\x1b[?2004h" << std::flush;
    }

    ~Terminal() {
        std::cout << "\x1b[0m\x1b[?2004l\x1b[?1004l\x1b[?1006l\x1b[?1000l\x1b[?7h\x1b[?25h\x1b[?1049l" << std::flush;
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &original_);
        reset_handlers();
    }

    static Size size(Size fallback) {
        winsize current{};
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &current) != 0 || !current.ws_col || !current.ws_row)
            return fallback;
        return {std::min<int>(current.ws_col, CellGrid::max_extent),
                std::min<int>(current.ws_row, CellGrid::max_extent)};
    }

private:
    void reset_handlers() noexcept {
        while (installed_ > 0) {
            --installed_;
            (void)sigaction(signals_[installed_], &handlers_[installed_], nullptr);
        }
    }

    static constexpr std::array signals_{SIGINT, SIGTERM, SIGHUP};
    std::array<struct sigaction, signals_.size()> handlers_{};
    size_t installed_ = 0;
    termios original_{};
};

int run_terminal(const LoadedViews& views, Size size) {
    using namespace std::chrono_literals;
    const char* color = std::getenv("COLORTERM");
    const auto palette = color && (std::string_view(color) == "truecolor" || std::string_view(color) == "24bit")
        ? TuiPalette::TrueColor : TuiPalette::Ansi256;
    Preview preview(views, Terminal::size(size));
    Terminal terminal;
    TuiAnsiEmitter emitter(palette);
    TuiInputParser parser;
    auto escape_deadline = std::chrono::steady_clock::time_point::max();
    while (!interrupted) {
        preview.resize(Terminal::size(size));
        const auto diff = emitter.emit(preview.frame());
        if (!diff.empty()) std::cout << diff << std::flush;
        if (!std::cout) return 1;
        preview.acknowledge_frame();
        pollfd input{STDIN_FILENO, POLLIN, 0};
        const auto ready = poll(&input, 1, parser.escape_pending() ? 25 : 100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) throw std::system_error(errno, std::generic_category(), "poll terminal");
        if (ready == 0) {
            if (parser.escape_pending() && std::chrono::steady_clock::now() >= escape_deadline)
                if (!preview.feed(parser.flush())) break;
            continue;
        }
        if (!(input.revents & POLLIN)) break;
        char buffer[4096];
        const auto count = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && errno != EIO) throw std::system_error(errno, std::generic_category(), "read terminal");
        if (count <= 0 || !preview.feed(parser.feed({buffer, static_cast<size_t>(count)}))) break;
        if (parser.escape_pending()) escape_deadline = std::chrono::steady_clock::now() + 25ms;
    }
    return interrupted ? 128 + interrupted : 0;
}
#endif

} // namespace
#endif // KOVA_HAS_UI_TUI

bool selects_tui(const Arguments& args) {
    return std::ranges::find(args, "--target=tui") != args.end();
}

int run_tui(const Arguments& args) {
#if !KOVA_HAS_UI_TUI
    (void)args;
    std::cerr << "kova-ui run --target=tui requires KOVA_UI_BUILD_TUI=ON\n";
    return 2;
#else
    if (std::ranges::find(args, "--help") != args.end() || std::ranges::find(args, "-h") != args.end()) {
        std::cout << "usage: kova-ui run --target=tui <unit> [--headless] [--size=COLSxROWS] [--events=FILE]\n"
                     "  A unit is ViewHIR JSON or JSONL from kova-ui check --emit-view-hir.\n"
                     "  Previews render first-frame state and provide local input editing.\n"
                     "  Ctrl-C or Ctrl-D exits. --events replays raw terminal bytes in headless mode.\n";
        return 0;
    }

    std::filesystem::path unit, events;
    Size size;
    bool headless = false, terminal_target = false;
    for (const auto& arg : args) {
        if (arg == "--target=tui") terminal_target = true;
        else if (arg == "--headless") headless = true;
        else if (arg.starts_with("--size=")) size = parse_size(std::string_view(arg).substr(7));
        else if (arg.starts_with("--events=") && arg.size() > 9) events = arg.substr(9);
        else if (!arg.starts_with('-') && unit.empty()) unit = arg;
        else throw std::invalid_argument("unrecognized terminal argument " + arg);
    }
    if (!terminal_target || unit.empty())
        throw std::invalid_argument("expected kova-ui run --target=tui <unit>");
    if (!events.empty()) headless = true;

    const auto views = parse_views(read_file(unit));
#ifndef _WIN32
    if (!headless && Terminal::available()) return run_terminal(views, size);
#endif
    Preview preview(views, size);
    if (!events.empty()) {
        TuiInputParser parser;
        if (preview.feed(parser.feed(read_file(events)))) (void)preview.feed(parser.flush());
    }
    std::cout << preview.frame().plain_text();
    return std::cout ? 0 : 1;
#endif
}

} // namespace kova::ui_tool
