// AppKit input and IOSurface presentation adapted from the supplied
// terminal window bridge. Application commands and layout stay in Kova.
#import <Cocoa/Cocoa.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>

@interface KovaShellTick : NSObject
@property(nonatomic) BOOL fired;
- (void)tick:(CADisplayLink*)link;
@end
@implementation KovaShellTick
- (void)tick:(CADisplayLink*)link { self.fired = YES; }
@end
#import <IOSurface/IOSurface.h>
#include "kova/ui_host/macos_host.hpp"
#include "../window_scene.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
namespace shell = kova::ui_host::shell;
using kova::ui::GpuRenderer;
using kova::ui::GpuSurface;
using kova::ui::GpuViewHost;
using kova::ui::GpuViewport;
using kova::ui::NodeId;
using kova::ui::PrimitiveKind;
using kova::ui::Role;
using kova::ui::TextInputClient;
using kova::ui::TextPoint;
using kova::ui::TextSelection;
using kova::ui::Utf16Range;
using kova::ui_host::MacOsActivationPolicy;
using kova::ui_host::MacOsDesktopEvent;
using kova::ui_host::MacOsEventKind;
using kova::ui_host::MacOsHostOptions;
using kova::ui_host::MacOsNativeHost;

namespace {

constexpr uint32_t kEvCap = 512;

struct ScriptPoint {
    float x = 0, y = 0;
    ScriptPoint resolve(const kova_win_shell_t* win) const;
};

struct Command {
    enum Kind { Move, Click, Wheel, Key, Text, Close } kind;
    uint64_t start = 0, end = 0, due = 0, interval = 0;
    size_t order = 0;
    ScriptPoint from{}, to{};
    int32_t dx = 0, dy = 0, sent_x = 0, sent_y = 0;
    uint32_t button = KOVA_WIN_MOUSE_LEFT, key = 0, mods = 0;
    std::string text;
    size_t offset = 0;

    // Earliest deadline first, preserving file order for simultaneous events.
    static bool later(const Command& a, const Command& b) {
        return a.due == b.due ? a.order > b.order : a.due > b.due;
    }
};

static std::string lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}

static uint32_t script_key(const std::string& token) {
    if (token.size() == 1 && token[0] >= '!' && token[0] <= '~') return token[0];
    static constexpr std::pair<std::string_view, uint32_t> names[] = {
        {"enter", KOVA_WIN_VKEY_ENTER}, {"return", KOVA_WIN_VKEY_ENTER},
        {"tab", KOVA_WIN_VKEY_TAB}, {"esc", KOVA_WIN_VKEY_ESC}, {"escape", KOVA_WIN_VKEY_ESC},
        {"backspace", KOVA_WIN_VKEY_BACKSPACE}, {"delete", KOVA_WIN_VKEY_DELETE},
        {"up", KOVA_WIN_VKEY_UP}, {"down", KOVA_WIN_VKEY_DOWN},
        {"left", KOVA_WIN_VKEY_LEFT}, {"right", KOVA_WIN_VKEY_RIGHT},
        {"home", KOVA_WIN_VKEY_HOME}, {"end", KOVA_WIN_VKEY_END},
        {"pageup", KOVA_WIN_VKEY_PAGE_UP}, {"page_up", KOVA_WIN_VKEY_PAGE_UP},
        {"pagedown", KOVA_WIN_VKEY_PAGE_DOWN}, {"page_down", KOVA_WIN_VKEY_PAGE_DOWN},
        {"space", ' '},
    };
    const auto key = lower_ascii(token);
    for (auto [name, value] : names) if (key == name) return value;
    if (key.size() == 2 && key[0] == 'f' && key[1] >= '1' && key[1] <= '9')
        return KOVA_WIN_VKEY_F1 + (key[1] - '1');
    if (key.size() == 3 && key.starts_with("f1") && key[2] >= '0' && key[2] <= '2')
        return KOVA_WIN_VKEY_F10 + (key[2] - '0');
    return 0;
}

static uint32_t script_mods(std::string tokens) {
    for (char& c : tokens) if (c == ',' || c == '+') c = ' ';
    std::istringstream in(lower_ascii(tokens));
    uint32_t mods = 0;
    for (std::string s; in >> s; ) {
        if (s == "cmd" || s == "super" || s == "meta") mods |= KOVA_WIN_MOD_SUPER;
        else if (s == "ctrl" || s == "control") mods |= KOVA_WIN_MOD_CTRL;
        else if (s == "shift") mods |= KOVA_WIN_MOD_SHIFT;
        else if (s == "alt" || s == "opt" || s == "option") mods |= KOVA_WIN_MOD_ALT;
    }
    return mods;
}

static size_t codepoint_bytes(std::string_view s) {
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    if (p[0] < 0xc2 || p[0] > 0xf4) return 1;
    size_t n = p[0] < 0xe0 ? 2 : p[0] < 0xf0 ? 3 : 4;
    if (s.size() < n) return 1;
    for (size_t i = 1; i < n; ++i) if ((p[i] & 0xc0) != 0x80) return 1;
    // Reject overlong encodings, surrogates and values above U+10FFFF.
    if ((p[0] == 0xe0 && p[1] < 0xa0) || (p[0] == 0xed && p[1] >= 0xa0) ||
        (p[0] == 0xf0 && p[1] < 0x90) || (p[0] == 0xf4 && p[1] >= 0x90)) return 1;
    return n;
}

// The surface may be clipped to the viewport while the recording retains the full rect.
static std::pair<uint32_t, uint32_t> dirty_rows(uint32_t y, uint32_t height,
                                                uint32_t begin, uint32_t end) {
    uint32_t y0 = begin > y ? std::min(begin - y, height) : 0;
    uint32_t y1 = end > y ? std::min(end - y, height) : height;
    if (y1 <= y0) return {0, height};
    return {y0, y1};
}

struct Recorder {
    std::string output;
    int fps = 30;
    bool draw_cursor = true, failed = false, has_frame = false;
    int fd = -1;
    pid_t pid = -1;
    uint32_t width = 0, height = 0;
    uint32_t last_x = 0, last_y = 0, last_w = 0, last_h = 0;
    uint64_t start_ms = 0, frames_written = 0;
    std::vector<uint8_t> rgba, scratch;

    explicit Recorder(const char* path) : output(path) {
        if (const char* value = std::getenv("KOVA_WIN_RECORD_FPS")) {
            int rate;
            auto [end, error] = std::from_chars(value, value + std::strlen(value), rate);
            if (error == std::errc{} && !*end) fps = std::clamp(rate, 1, 120);
        }
        if (const char* value = std::getenv("KOVA_WIN_RECORD_CURSOR")) {
            const auto flag = lower_ascii(value);
            draw_cursor = flag != "0" && flag != "false" && flag != "off";
        }
    }
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    void close_pipe() {
        if (fd >= 0) close(fd);
        fd = -1;
    }

    ~Recorder() {
        close_pipe();
        if (pid > 0) {
            int status;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
    }

    bool start(uint64_t now, uint32_t w, uint32_t h) try {
        if (w > 16384 || h > 16384) return false;
        width = w;
        height = h;
        start_ms = now;
        rgba.resize(size_t(w) * h * 4);
        scratch.resize(rgba.size());

        const auto size = std::to_string(w) + "x" + std::to_string(h);
        const auto rate = std::to_string(fps);
        const char* filter = w > 1280 ? "scale=1280:-2:flags=lanczos,format=yuv420p"
                                      : "scale=trunc(iw/2)*2:trunc(ih/2)*2,format=yuv420p";
        const char* program = "/opt/homebrew/bin/ffmpeg";
        if (access(program, X_OK) != 0) program = "ffmpeg";
        const char* args[] = {"ffmpeg", "-y", "-loglevel", "error", "-f", "rawvideo",
            "-pix_fmt", "rgba", "-s", size.c_str(), "-r", rate.c_str(), "-i", "pipe:0",
            "-vf", filter, "-c:v", "libx264", "-preset", "fast", "-crf", "19",
            "-movflags", "+faststart", output.c_str(), nullptr};

        int ends[2];
        if (pipe(ends) < 0) return false;
        // Configure before fork so another encoder cannot inherit a writer across exec.
        if (fcntl(ends[1], F_SETFD, FD_CLOEXEC) < 0 || fcntl(ends[1], F_SETNOSIGPIPE, 1) < 0) {
            close(ends[0]);
            close(ends[1]);
            return false;
        }
        pid = fork();
        if (pid == 0) {
            close(ends[1]);
            if (ends[0] != STDIN_FILENO) {
                if (dup2(ends[0], STDIN_FILENO) < 0) _exit(127);
                close(ends[0]);
            }
            execvp(program, const_cast<char* const*>(args));
            _exit(127);
        }
        close(ends[0]);
        if (pid < 0) {
            close(ends[1]);
            return false;
        }
        fd = ends[1];
        return true;
    } catch (...) {
        return false;
    }

    void capture(uint64_t origin, const uint8_t* fb, size_t stride, uint32_t x, uint32_t y,
                 uint32_t w, uint32_t h, uint32_t dirty_begin, uint32_t dirty_end) {
        if (failed) return;
        if (!has_frame && !start(origin, w, h)) {
            failed = true;
            return;
        }
        const uint32_t cols = std::min(w, width), rows = std::min(h, height);
        auto [y0, y1] = dirty_rows(y, h, dirty_begin, dirty_end);
        const bool resized = width != w || height != h;
        if (resized) {
            for (size_t i = 0; i < rgba.size(); i += 4) {
                rgba[i] = rgba[i+1] = rgba[i+2] = 0;
                rgba[i+3] = 255;
            }
        }
        if (!has_frame || resized || last_x != x || last_y != y || last_w != w || last_h != h) {
            y0 = 0;
            y1 = rows;
        }
        const auto* src = fb + size_t(y + (h - rows)/2) * stride + size_t(x + (w - cols)/2) * 4;
        auto* dst = rgba.data() + (size_t((height - rows)/2) * width + (width - cols)/2) * 4;
        for (uint32_t row = y0; row < y1; ++row)
            std::memcpy(dst + size_t(row) * width * 4, src + size_t(row) * stride, size_t(cols) * 4);
        last_x = x;
        last_y = y;
        last_w = w;
        last_h = h;
        has_frame = true;
    }

    bool write_frame(const uint8_t* bytes) {
        size_t left = rgba.size();
        while (left) {
            const auto count = write(fd, bytes, left);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                failed = true;
                close_pipe();
                return false;
            }
            bytes += count;
            left -= count;
        }
        ++frames_written;
        return true;
    }
};

struct Automation {
    uint64_t create_ms = kova_win_monotonic_ms();
    uint64_t first_present_ms = 0;
    uint64_t max_elapsed_ms = 0;
    bool started_events = false, resume_on_drain = false;
    std::unique_ptr<Recorder> recorder;

    std::vector<Command> commands;
    bool scripted = false, cursor_visible = false, mouse_pressed = false, ripple_active = false;
    ScriptPoint cursor{}, ripple{};
    uint64_t ripple_ms = 0;

    void load(const char* path);
    void advance(kova_win_shell_t* win);
    void pointer(ScriptPoint p, uint32_t kind, uint64_t now) {
        cursor_visible = true;
        cursor = p;
        if (kind == KOVA_WIN_EV_MOUSE_DOWN) {
            mouse_pressed = true;
            ripple = p;
            ripple_ms = now;
            ripple_active = true;
        } else if (kind == KOVA_WIN_EV_MOUSE_UP) {
            mouse_pressed = false;
        }
    }
    void overlay(float scale, uint64_t now);
    void flush(float scale);
};

void Automation::overlay(float scale, uint64_t now) {
    auto& rec = *recorder;
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    if (!rgb) return;
    CGContextRef ctx = CGBitmapContextCreate(rec.scratch.data(), rec.width, rec.height, 8,
        size_t(rec.width) * 4, rgb, CGBitmapInfo(kCGImageAlphaPremultipliedLast) | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(rgb);
    if (!ctx) return;
    // Map Core Graphics' bottom-left origin to the flipped view's logical points.
    CGContextTranslateCTM(ctx, 0, rec.height);
    CGContextScaleCTM(ctx, scale, -scale);
    CGContextSetShouldAntialias(ctx, true);
    if (ripple_active && now >= ripple_ms) {
        const float p = (now - ripple_ms) / 380.0f;
        if (p < 1) {
            const float radius = 6 + 22 * p;
            CGContextSetLineWidth(ctx, 2.2);
            CGContextSetRGBStrokeColor(ctx, 56/255.0, 224/255.0, 1, 0.85 * (1 - p));
            CGContextStrokeEllipseInRect(ctx, CGRectMake(ripple.x - radius, ripple.y - radius,
                                                        2 * radius, 2 * radius));
        } else ripple_active = false;
    }

    constexpr CGPoint arrow[] = {{0, 0}, {14, 13}, {8.5, 13}, {11.5, 19},
                                 {8, 20.5}, {5, 14.5}, {0, 19}};
    CGContextTranslateCTM(ctx, cursor.x, cursor.y);
    if (mouse_pressed) CGContextScaleCTM(ctx, 0.94, 0.94);
    CGContextAddLines(ctx, arrow, std::size(arrow));
    CGContextClosePath(ctx);
    CGContextSetLineWidth(ctx, 1.5);
    CGContextSetRGBStrokeColor(ctx, 16/255.0, 20/255.0, 28/255.0, 1);
    CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
    CGContextDrawPath(ctx, kCGPathFillStroke);
    CGContextRelease(ctx);
}

void Automation::flush(float scale) {
    if (!recorder || recorder->failed || !recorder->has_frame || recorder->fd < 0) return;
    auto& rec = *recorder;
    const auto now = kova_win_monotonic_ms();
    const auto elapsed = now >= rec.start_ms ? now - rec.start_ms : 0;
    if (rec.frames_written * 1000 / rec.fps > elapsed) return;
    const uint8_t* frame = rec.rgba.data();
    if (rec.draw_cursor && cursor_visible) {
        std::memcpy(rec.scratch.data(), frame, rec.rgba.size());
        overlay(scale, now);
        frame = rec.scratch.data();
    }
    // Frame zero is always due. Reuse the overlay for this bounded catch-up batch.
    for (unsigned i = 0; i < 15 && rec.frames_written * 1000 / rec.fps <= elapsed; ++i) {
        if (!rec.write_frame(frame)) break;
    }
}

void Automation::load(const char* path) {
    scripted = true;
    std::ifstream file(path);
    for (std::string line; std::getline(file, line); ) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream in(line);
        std::string op, token;
        Command cmd{};
        if (!(in >> op) || op.front() == '#' || !(in >> cmd.start)) continue;
        auto point = [&](ScriptPoint& p) {
            return (in >> p.x >> p.y) && std::isfinite(p.x) && std::isfinite(p.y);
        };
        if (op == "move" || op == "wheel") {
            if (!(in >> cmd.end) || !point(cmd.from)) continue;
            if (op == "move") {
                cmd.kind = Command::Move;
                if (!point(cmd.to)) continue;
            } else {
                cmd.kind = Command::Wheel;
                if (!(in >> cmd.dx >> cmd.dy)) continue;
            }
        } else if (op == "click") {
            cmd.kind = Command::Click;
            if (!point(cmd.from)) continue;
            if (in >> token && token == "right") cmd.button = KOVA_WIN_MOUSE_RIGHT;
        } else if (op == "key") {
            cmd.kind = Command::Key;
            if (!(in >> token) || !(cmd.key = script_key(token))) continue;
            if (std::getline(in, token)) cmd.mods = script_mods(token);
        } else if (op == "text") {
            cmd.kind = Command::Text;
            if (!(in >> cmd.interval)) continue;
            while (in.peek() == ' ' || in.peek() == '\t') in.get();
            if (!std::getline(in, cmd.text) || cmd.text.empty()) continue;
        } else if (op == "close") {
            cmd.kind = Command::Close;
        } else continue;
        cmd.due = cmd.start;
        cmd.order = commands.size();
        commands.push_back(std::move(cmd));
    }
    std::make_heap(commands.begin(), commands.end(), Command::later);
}

struct EvRing {
    kova_win_event_c_t items[kEvCap] = {};
    uint32_t head = 0;
    uint32_t tail = 0;
    void push(const kova_win_event_c_t& ev) {
        uint32_t next = (head + 1u) % kEvCap;
        if (next == tail) tail = (tail + 1u) % kEvCap;
        items[head] = ev;
        head = next;
    }
    bool pop(kova_win_event_c_t* out) {
        if (head == tail) return false;
        *out = items[tail];
        tail = (tail + 1u) % kEvCap;
        return true;
    }
};

size_t clamp_utf8_len(const char* s, size_t n, size_t cap) {
    if (n <= cap) return n;
    size_t len = cap;
    while (len > 0 && ((uint8_t)s[len] & 0xc0u) == 0x80u) len--;
    return len;
}

uint32_t translate_mods(NSEventModifierFlags flags) {
    uint32_t m = 0;
    if (flags & NSEventModifierFlagShift)   m |= KOVA_WIN_MOD_SHIFT;
    if (flags & NSEventModifierFlagControl) m |= KOVA_WIN_MOD_CTRL;
    if (flags & NSEventModifierFlagOption)  m |= KOVA_WIN_MOD_ALT;
    if (flags & NSEventModifierFlagCommand) m |= KOVA_WIN_MOD_SUPER;
    return m;
}

uint32_t translate_vkey(NSEvent* event) {
    switch (event.keyCode) {
        case 36: case 76: return KOVA_WIN_VKEY_ENTER;
        case 48: return KOVA_WIN_VKEY_TAB;
        case 53: return KOVA_WIN_VKEY_ESC;
        case 51: return KOVA_WIN_VKEY_BACKSPACE;
        case 117: return KOVA_WIN_VKEY_DELETE;
        case 115: return KOVA_WIN_VKEY_HOME;
        case 119: return KOVA_WIN_VKEY_END;
        case 116: return KOVA_WIN_VKEY_PAGE_UP;
        case 121: return KOVA_WIN_VKEY_PAGE_DOWN;
        case 123: return KOVA_WIN_VKEY_LEFT;
        case 124: return KOVA_WIN_VKEY_RIGHT;
        case 126: return KOVA_WIN_VKEY_UP;
        case 125: return KOVA_WIN_VKEY_DOWN;
        default: break;
    }
    NSString* chars = event.charactersIgnoringModifiers;
    if (chars.length > 0) {
        unichar ch = [chars characterAtIndex:0];
        if (ch >= 0x20 && ch <= 0x7e) return (uint32_t)ch;
    }
    return 0;
}

std::string utf16_to_utf8(std::u16string_view u16) {
    if (u16.empty()) return {};
    @autoreleasepool {
        NSString* ns = [[NSString alloc] initWithCharacters:reinterpret_cast<const unichar*>(u16.data())
                                                     length:u16.size()];
        const char* c = ns ? ns.UTF8String : "";
        return c ? std::string(c) : std::string();
    }
}

/* Bridges double-buffered IOSurface frames into MacOsNativeHost's GpuViewHost / CADisplayLink. */
class ShellGpuRenderer final : public GpuRenderer {
public:
    void publish_surface(std::shared_ptr<const GpuSurface> surf) {
        std::lock_guard<std::mutex> lk(mu_);
        latest_ = std::move(surf);
    }
    void resize(GpuViewport viewport) noexcept override {
        std::lock_guard<std::mutex> lk(mu_);
        vp_ = viewport;
    }
    std::shared_ptr<const GpuSurface> render(std::stop_token) noexcept override {
        std::lock_guard<std::mutex> lk(mu_);
        return latest_;
    }
private:
    std::mutex mu_;
    GpuViewport vp_{};
    std::shared_ptr<const GpuSurface> latest_;
};

} // namespace

struct kova_win_shell {
    static constexpr uint32_t kSurfaceCount = 3u;
    std::unique_ptr<MacOsNativeHost> host;
    std::shared_ptr<GpuViewHost> gpu_host;
    ShellGpuRenderer* gpu_renderer = nullptr; /* owned by gpu_host */
    NSWindow* window = nil;
    id local_monitor = nil;
    id colors_monitor = nil;
    id accessibility_monitor = nil;
    NSTrackingArea* tracking = nil;
    NSCursor* cursor = NSCursor.arrowCursor;
    EvRing queue;
    IOSurfaceRef surfaces[kSurfaceCount] = {NULL, NULL, NULL};
    uint32_t last_surf_idx = 0;
    uint32_t surf_w = 0;
    uint32_t surf_h = 0;
    uint32_t pending_y0[kSurfaceCount] = {0, 0, 0};
    uint32_t pending_y1[kSurfaceCount] = {0, 0, 0};
    bool surf_initialized[kSurfaceCount] = {false, false, false};
    uint32_t width_px = 0;
    uint32_t height_px = 0;
    float scale = 1.0f;
    bool resize_pending = false;
    uint32_t origin_x = 0, origin_y = 0, copy_w = 0, copy_h = 0;
    kova::ui::Rect ime_caret = {16.0f, 16.0f, 2.0f, 16.0f};
    std::u16string marked_u16;
    Utf16Range marked_sel = {0, 0};
    std::unique_ptr<Automation> automation;
};


static void push_utf8_event(kova_win_shell_t* win, uint32_t kind, std::string_view text, uint32_t cursor) {
    do {
        kova_win_event_c_t ev{};
        ev.kind = kind;
        ev.utf8_len = uint32_t(clamp_utf8_len(text.data(), text.size(), sizeof ev.utf8_bytes));
        ev.preedit_cursor = std::min(cursor, ev.utf8_len);
        if (ev.utf8_len) memcpy(ev.utf8_bytes, text.data(), ev.utf8_len);
        win->queue.push(ev);
        text.remove_prefix(ev.utf8_len);
    } while (kind == KOVA_WIN_EV_TEXT && !text.empty());
}

ScriptPoint ScriptPoint::resolve(const kova_win_shell_t* win) const {
    if (x < 0 || x > 1 || y < 0 || y > 1) return *this;
    const float scale = std::max(win->scale, 0.1f);
    return {x * (win->width_px / scale), y * (win->height_px / scale)};
}

void Automation::advance(kova_win_shell_t* win) {
    if (commands.empty()) return;
    const auto now = kova_win_monotonic_ms();
    const auto origin = first_present_ms ? first_present_ms : create_ms;
    const auto elapsed = std::max(max_elapsed_ms, now >= origin ? now - origin : 0);
    max_elapsed_ms = elapsed;
    auto& queue = win->queue;
    resume_on_drain = false;
    while (!commands.empty() && commands.front().due <= elapsed) {
        // Reserve room for both halves of a move + down. Resume large text bursts on drain.
        if ((queue.head + kEvCap - queue.tail) % kEvCap >= kEvCap - 2) {
            resume_on_drain = true;
            break;
        }
        std::pop_heap(commands.begin(), commands.end(), Command::later);
        Command& c = commands.back();
        kova_win_event_c_t ev{};
        auto position = [&](ScriptPoint p) {
            ev.mouse_x = p.x;
            ev.mouse_y = p.y;
            pointer(p, ev.kind, now);
        };
        bool finished = true;
        switch (c.kind) {
        case Command::Move:
        case Command::Wheel: {
            finished = elapsed >= c.end;
            if (!finished) c.due = std::min(c.end, elapsed + (c.kind == Command::Move ? 16 : 33));
            const double t = finished ? 1.0 : double(elapsed - c.start) / double(c.end - c.start);
            const ScriptPoint from = c.from.resolve(win);
            if (c.kind == Command::Move) {
                const ScriptPoint to = c.to.resolve(win);
                const double ease = t < 0.5 ? 4*t*t*t : 1 - std::pow(2 - 2*t, 3) / 2;
                ev.kind = KOVA_WIN_EV_MOUSE_MOVE;
                position({float(std::lerp(from.x, to.x, ease)), float(std::lerp(from.y, to.y, ease))});
            } else {
                ev.kind = KOVA_WIN_EV_WHEEL;
                position(from);
                const auto x = int32_t(std::lround(c.dx * t));
                const auto y = int32_t(std::lround(c.dy * t));
                ev.delta_x = x - c.sent_x;
                ev.delta_y = y - c.sent_y;
                c.sent_x = x;
                c.sent_y = y;
            }
            break;
        }
        case Command::Click: {
            const bool down = c.due == c.start;
            ev.kind = down ? KOVA_WIN_EV_MOUSE_DOWN : KOVA_WIN_EV_MOUSE_UP;
            position(c.from.resolve(win));
            if (down) {
                auto move = ev;
                move.kind = KOVA_WIN_EV_MOUSE_MOVE;
                queue.push(move);
                c.due += 90;
                finished = false;
            }
            ev.mouse_button = c.button;
            ev.click_count = 1;
            break;
        }
        case Command::Key:
            ev.kind = KOVA_WIN_EV_KEYDOWN;
            ev.key_code = c.key;
            ev.mods = c.mods;
            break;
        case Command::Text: {
            auto remaining = std::string_view(c.text).substr(c.offset);
            auto cp = remaining.substr(0, codepoint_bytes(remaining));
            ev.kind = KOVA_WIN_EV_TEXT;
            ev.utf8_len = uint32_t(cp.size());
            std::memcpy(ev.utf8_bytes, cp.data(), cp.size());
            c.offset += cp.size();
            c.due += c.interval;
            finished = c.offset == c.text.size();
            break;
        }
        case Command::Close:
            ev.kind = KOVA_WIN_EV_CLOSE;
            break;
        }
        if (ev.kind != KOVA_WIN_EV_WHEEL || ev.delta_x || ev.delta_y) {
            queue.push(ev);
            started_events = true;
        }
        if (finished) commands.pop_back();
        else std::push_heap(commands.begin(), commands.end(), Command::later);
    }
}

static void queue_resize(kova_win_shell_t* win) {
    win->resize_pending = true;
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_RESIZE;
    ev.width_px = win->width_px;
    ev.height_px = win->height_px;
    ev.scale = win->scale;
    win->queue.push(ev);
}

static bool ensure_iosurfaces(kova_win_shell_t* win, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || w > 16384u || h > 16384u) return false;
    bool all_ready = (win->surf_w == w && win->surf_h == h);
    for (uint32_t i = 0; i < kova_win_shell::kSurfaceCount; ++i) {
        if (!win->surfaces[i]) all_ready = false;
    }
    if (all_ready) return true;
    for (uint32_t i = 0; i < kova_win_shell::kSurfaceCount; ++i) {
        if (win->surfaces[i]) { CFRelease(win->surfaces[i]); win->surfaces[i] = NULL; }
        win->surf_initialized[i] = false;
        win->pending_y0[i] = 0;
        win->pending_y1[i] = h;
    }
    NSDictionary* props = @{
        (__bridge id)kIOSurfaceWidth: @(w),
        (__bridge id)kIOSurfaceHeight: @(h),
        (__bridge id)kIOSurfaceBytesPerElement: [NSNumber numberWithInt:4],
        (__bridge id)kIOSurfaceBytesPerRow: @((uint64_t)w * 4ull),
        (__bridge id)kIOSurfacePixelFormat: [NSNumber numberWithUnsignedInt:kCVPixelFormatType_32BGRA],
    };
    for (uint32_t i = 0; i < kova_win_shell::kSurfaceCount; ++i) {
        win->surfaces[i] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!win->surfaces[i]) {
            for (uint32_t j = 0; j < i; ++j) {
                CFRelease(win->surfaces[j]);
                win->surfaces[j] = NULL;
            }
            win->surf_w = 0;
            win->surf_h = 0;
            return false;
        }
    }
    win->surf_w = w;
    win->surf_h = h;
    win->last_surf_idx = 0;
    return true;
}


bool kova_win_supported(void) { return true; }

bool kova_win_system_dark_mode(void) {
    @autoreleasepool {
        if (@available(macOS 10.14, *)) {
            NSAppearance* appearance = NSApp.effectiveAppearance ?: NSAppearance.currentAppearance;
            return [[appearance bestMatchFromAppearancesWithNames:
                @[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]] isEqualToString:NSAppearanceNameDarkAqua];
        }
        return false;
    }
}

bool kova_win_system_reduced_motion(void) {
    return NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
}

uint32_t kova_win_system_accent_rgba(void) {
    @autoreleasepool {
        if (@available(macOS 10.14, *)) {
            NSColor* c = [NSColor.controlAccentColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
            auto channel = [](CGFloat x) { return uint32_t(std::lround(std::clamp(x, 0., 1.) * 255)); };
            if (c) return (channel(c.redComponent) << 24) | (channel(c.greenComponent) << 16) |
                          (channel(c.blueComponent) << 8) | 255u;
        }
        return 0x3B82F6FFu;
    }
}

uint32_t kova_win_refresh_rate_hz(kova_win_shell_t* win) {
    if (@available(macOS 12.0, *)) {
        if (win && win->window.screen.maximumFramesPerSecond > 0)
            return uint32_t(win->window.screen.maximumFramesPerSecond);
    }
    return 60;
}

bool kova_win_wait_vblank(kova_win_shell_t* win) {
    if (!win || !win->window.screen || win->window.miniaturized) return false;
    @autoreleasepool {
        if (@available(macOS 14.0, *)) {
            KovaShellTick* tick = [KovaShellTick new];
            CADisplayLink* link = [win->window.screen displayLinkWithTarget:tick selector:@selector(tick:)];
            NSRunLoop* loop = NSRunLoop.currentRunLoop;
            NSString* mode = @"KovaShellFrameWait";
            [link addToRunLoop:loop forMode:mode];
            NSDate* deadline = [NSDate dateWithTimeIntervalSinceNow:0.1];
            while (!tick.fired && deadline.timeIntervalSinceNow > 0 &&
                   [loop runMode:mode beforeDate:deadline]) {}
            [link invalidate];
            return tick.fired;
        }
        return false;
    }
}
bool kova_win_uses_kova_ui_host(void) { return true; }

uint32_t kova_win_host_scene_node_count(const kova_win_shell_t* win) {
    if (!win || !win->host) return 0u;
    return (uint32_t)win->host->node_count();
}

static kova_win_shell_t* create_window_impl(kova_win_shell_t* owner,
                                            const uint8_t* title_utf8, size_t title_len,
                                            uint32_t width_px, uint32_t height_px,
                                            uint32_t popup_flags) {
    if (width_px == 0 || height_px == 0 || width_px > 16384u || height_px > 16384u) return NULL;
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSScreen* target_screen = (owner && owner->window && owner->window.screen)
            ? owner->window.screen : NSScreen.mainScreen;
        CGFloat sc = (owner && owner->window && owner->window.backingScaleFactor > 0.0)
            ? owner->window.backingScaleFactor
            : (target_screen ? target_screen.backingScaleFactor : 2.0);
        if (sc <= 0.0) sc = 1.0;
        uint32_t log_w = (uint32_t)std::max<long>(1L, std::lround((double)width_px / sc));
        uint32_t log_h = (uint32_t)std::max<long>(1L, std::lround((double)height_px / sc));

        kova_win_shell_t* win = new (std::nothrow) kova_win_shell();
        if (!win) return NULL;

        try {
            const char* script = std::getenv("KOVA_WIN_E2E_SCRIPT");
            const char* output = std::getenv("KOVA_WIN_RECORD_MP4");
            if ((script && *script) || (output && *output)) {
                win->automation = std::make_unique<Automation>();
                if (script && *script) win->automation->load(script);
                if (output && *output) win->automation->recorder = std::make_unique<Recorder>(output);
            }
            MacOsHostOptions opts{};
            opts.title = (title_utf8 && title_len > 0)
                ? std::string(reinterpret_cast<const char*>(title_utf8), title_len)
                : std::string("Kova");
            opts.width = log_w;
            opts.height = log_h;
            opts.activation_policy = MacOsActivationPolicy::Regular;
            opts.non_activating_panel = false;

            win->host = std::make_unique<MacOsNativeHost>(opts);
            void* raw_win = win->host->create_window();
            if (!raw_win) { delete win; return NULL; }
            win->window = (__bridge NSWindow*)raw_win;
            win->window.acceptsMouseMovedEvents = YES;
            if (owner && owner->window) {
                NSRect parentFrame = owner->window.frame;
                NSRect frame = win->window.frame;
                NSScreen* screen = owner->window.screen ?: target_screen;
                if (screen) {
                    NSRect vis = screen.visibleFrame;
                    if (frame.size.width > vis.size.width) frame.size.width = vis.size.width;
                    if (frame.size.height > vis.size.height) frame.size.height = vis.size.height;
                    frame.origin.x = parentFrame.origin.x + (parentFrame.size.width - frame.size.width) * 0.5;
                    frame.origin.y = parentFrame.origin.y + (parentFrame.size.height - frame.size.height) * 0.5;
                    if (NSMaxX(frame) > NSMaxX(vis)) frame.origin.x = NSMaxX(vis) - frame.size.width;
                    if (NSMaxY(frame) > NSMaxY(vis)) frame.origin.y = NSMaxY(vis) - frame.size.height;
                    if (frame.origin.x < vis.origin.x) frame.origin.x = vis.origin.x;
                    if (frame.origin.y < vis.origin.y) frame.origin.y = vis.origin.y;
                } else {
                    frame.origin.x = parentFrame.origin.x + (parentFrame.size.width - frame.size.width) * 0.5;
                    frame.origin.y = parentFrame.origin.y + (parentFrame.size.height - frame.size.height) * 0.5;
                }
                [win->window setFrame:frame display:NO];
                if (popup_flags & KOVA_WIN_POPUP_OWNED) {
                    [owner->window addChildWindow:win->window ordered:NSWindowAbove];
                }
            } else {
                [win->window center];
            }
            if (popup_flags & KOVA_WIN_POPUP_TOPMOST) {
                win->window.level = NSFloatingWindowLevel;
            }
            [NSApp activateIgnoringOtherApps:YES];

            CGFloat actual_sc = win->window.backingScaleFactor > 0.0 ? win->window.backingScaleFactor : sc;
            NSRect bounds = win->window.contentView.bounds;
            shell::layout(*win->host, bounds.size.width, bounds.size.height, true);


            auto renderer = std::make_unique<ShellGpuRenderer>();
            win->gpu_renderer = renderer.get();
            win->gpu_host = std::make_shared<GpuViewHost>(std::move(renderer));
            win->host->set_gpu_view(shell::canvas, win->gpu_host);

            /* Bind kova-ui's native <NSTextInputClient> (KovaTextInputView) for CJK IME preedit & text commit. */
            auto client = std::make_shared<TextInputClient>();
            client->replace_text = [win](std::optional<Utf16Range>, std::u16string_view u16) {
                win->marked_u16.clear();
                win->marked_sel = {0, 0};
                push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, "", 0);
                std::string u8 = utf16_to_utf8(u16);
                if (!u8.empty()) push_utf8_event(win, KOVA_WIN_EV_TEXT, u8, 0);
            };
            client->set_marked_text = [win](std::optional<Utf16Range>, std::u16string_view u16, Utf16Range sel) {
                win->marked_u16.assign(u16.begin(), u16.end());
                win->marked_sel = sel;
                std::string full_u8 = utf16_to_utf8(win->marked_u16);
                uint32_t pref_end = std::min<uint32_t>(sel.start, (uint32_t)win->marked_u16.size());
                std::string pref_u8 = utf16_to_utf8(std::u16string_view(win->marked_u16).substr(0, pref_end));
                push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, full_u8, (uint32_t)pref_u8.size());
            };
            client->unmark_text = [win]() {
                win->marked_u16.clear();
                win->marked_sel = {0, 0};
                push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, "", 0);
            };
            client->insert_newline = [win]() {
                kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_KEYDOWN; ev.key_code = KOVA_WIN_VKEY_ENTER;
                win->queue.push(ev);
            };
            client->delete_backward = [win]() {
                kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_KEYDOWN; ev.key_code = KOVA_WIN_VKEY_BACKSPACE;
                win->queue.push(ev);
            };
            client->delete_forward = [win]() {
                kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_KEYDOWN; ev.key_code = KOVA_WIN_VKEY_DELETE;
                win->queue.push(ev);
            };
            client->selection = []() { return TextSelection{0, 0}; };
            client->marked_range = [win]() -> std::optional<Utf16Range> {
                if (win->marked_u16.empty()) return std::nullopt;
                return Utf16Range{0, (uint32_t)win->marked_u16.size()};
            };
            client->text_for_range = [win](Utf16Range r) -> std::u16string {
                if (r.start >= win->marked_u16.size() || r.start >= r.end) return {};
                return win->marked_u16.substr(r.start, std::min<size_t>(r.end - r.start, win->marked_u16.size() - r.start));
            };
            client->bounds_for_range = [win](Utf16Range) -> std::optional<kova::ui::Rect> { return win->ime_caret; };
            client->character_index_at = [](TextPoint) -> std::optional<uint32_t> { return 0u; };
            client->document_length = [win]() { return win->marked_u16.size(); };

            win->host->bind_text_input(shell::canvas, client);
            win->host->focus_text_input(shell::canvas);

            /* Bridge raw desktop events (arrows/Tab/Esc/Ctrl/Cmd shortcuts, mouse, wheel) not yet in MacOsEventKind. */
            NSView* trackedView = (__bridge NSView*)win->host->native_view();
            win->tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                options:NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways |
                        NSTrackingInVisibleRect | NSTrackingEnabledDuringMouseDrag
                owner:trackedView userInfo:nil];
            [trackedView addTrackingArea:win->tracking];
            NSEventMask mask = NSEventMaskMouseExited | NSEventMaskMouseEntered |
                               NSEventMaskOtherMouseDown | NSEventMaskOtherMouseUp | NSEventMaskOtherMouseDragged |
                               NSEventMaskKeyDown | NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp |
                               NSEventMaskRightMouseDown | NSEventMaskRightMouseUp | NSEventMaskRightMouseDragged | NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged |
                               NSEventMaskScrollWheel;
            win->local_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:mask handler:^NSEvent*(NSEvent* e) {
                if (!win || !win->window || e.window != win->window) return e;
                NSView* root = (__bridge NSView*)win->host->native_view();
                if (e.type == NSEventTypeMouseExited || e.type == NSEventTypeMouseEntered) {
                    if (e.trackingArea != win->tracking) return e;
                    if (e.type == NSEventTypeMouseExited) {
                        kova_win_event_c_t leave{};
                        leave.kind = KOVA_WIN_EV_MOUSE_LEAVE;
                        if (auto* a = win->automation.get(); a && !a->scripted) a->cursor_visible = false;
                        win->queue.push(leave);
                        [NSCursor.arrowCursor set];
                    } else {
                        [win->cursor set];
                    }
                    return e;
                }
                if (e.type == NSEventTypeScrollWheel) {
                    kova_win_event_c_t ev{};
                    ev.kind = KOVA_WIN_EV_WHEEL;
                    ev.mods = translate_mods(e.modifierFlags);
                    NSPoint p = root ? [root convertPoint:e.locationInWindow fromView:nil] : e.locationInWindow;
                    ev.mouse_x = (float)p.x;
                    ev.mouse_y = (float)p.y;
                    ev.delta_x = (int32_t)llround(e.scrollingDeltaX);
                    ev.delta_y = (int32_t)llround(e.scrollingDeltaY);
                    if (auto* a = win->automation.get(); a && !a->scripted)
                        a->pointer({ev.mouse_x, ev.mouse_y}, ev.kind, kova_win_monotonic_ms());
                    win->queue.push(ev);
                    return nil;
                }
                if (e.type == NSEventTypeLeftMouseDown || e.type == NSEventTypeLeftMouseUp ||
                    e.type == NSEventTypeRightMouseDown || e.type == NSEventTypeRightMouseUp ||
                    e.type == NSEventTypeRightMouseDragged || e.type == NSEventTypeMouseMoved ||
                    e.type == NSEventTypeOtherMouseDown || e.type == NSEventTypeOtherMouseUp ||
                    e.type == NSEventTypeOtherMouseDragged || e.type == NSEventTypeLeftMouseDragged) {
                    NSPoint p = root ? [root convertPoint:e.locationInWindow fromView:nil] : e.locationInWindow;
                    kova_win_event_c_t ev{};
                    if (e.type == NSEventTypeOtherMouseDown || e.type == NSEventTypeOtherMouseUp) {
                        if (e.buttonNumber < KOVA_WIN_MOUSE_MIDDLE) return e;
                        ev.kind = e.type == NSEventTypeOtherMouseDown ? KOVA_WIN_EV_MOUSE_DOWN : KOVA_WIN_EV_MOUSE_UP;
                        ev.mouse_button = uint32_t(e.buttonNumber);
                    }
                    else if (e.type == NSEventTypeLeftMouseDown) { ev.kind = KOVA_WIN_EV_MOUSE_DOWN; ev.mouse_button = KOVA_WIN_MOUSE_LEFT; }
                    else if (e.type == NSEventTypeRightMouseDown) { ev.kind = KOVA_WIN_EV_MOUSE_DOWN; ev.mouse_button = KOVA_WIN_MOUSE_RIGHT; }
                    else if (e.type == NSEventTypeRightMouseUp) { ev.kind = KOVA_WIN_EV_MOUSE_UP; ev.mouse_button = KOVA_WIN_MOUSE_RIGHT; }
                    else if (e.type == NSEventTypeLeftMouseUp) { ev.kind = KOVA_WIN_EV_MOUSE_UP; ev.mouse_button = KOVA_WIN_MOUSE_LEFT; }
                    else { ev.kind = KOVA_WIN_EV_MOUSE_MOVE; ev.mouse_button = KOVA_WIN_MOUSE_LEFT; }
                    ev.mods = translate_mods(e.modifierFlags);
                    ev.mouse_x = (float)p.x;
                    ev.mouse_y = (float)p.y;
                    ev.click_count = (uint32_t)e.clickCount;
                    if (auto* a = win->automation.get(); a && !a->scripted)
                        a->pointer({ev.mouse_x, ev.mouse_y}, ev.kind, kova_win_monotonic_ms());
                    win->queue.push(ev);
                    if (e.type == NSEventTypeLeftMouseDown) win->host->focus_text_input(shell::canvas);
                    return e;
                }
                if (e.type == NSEventTypeKeyDown) {
                    uint32_t mods = translate_mods(e.modifierFlags);
                    uint32_t vkey = translate_vkey(e);
                    uint32_t vkey_low = (vkey >= 'A' && vkey <= 'Z') ? (vkey + 32u) : vkey;
                    /* Always let macOS AppKit handle standard system shortcuts (Cmd+Q/H/M/W/Tab/Space/`). */
                    bool is_sys_shortcut = MacOsNativeHost::is_system_shortcut(vkey_low, static_cast<uint8_t>(mods)) ||
                                           (mods == KOVA_WIN_MOD_SUPER && vkey_low == 'w');
                    if (is_sys_shortcut) return e;
                    bool composing = !win->marked_u16.empty();
                    bool has_ctrl_cmd = (mods & (KOVA_WIN_MOD_CTRL | KOVA_WIN_MOD_SUPER)) != 0;
                    bool is_nav_key = (vkey == KOVA_WIN_VKEY_UP || vkey == KOVA_WIN_VKEY_DOWN ||
                                       vkey == KOVA_WIN_VKEY_LEFT || vkey == KOVA_WIN_VKEY_RIGHT ||
                                       vkey == KOVA_WIN_VKEY_HOME || vkey == KOVA_WIN_VKEY_END ||
                                       vkey == KOVA_WIN_VKEY_PAGE_UP || vkey == KOVA_WIN_VKEY_PAGE_DOWN ||
                                       vkey == KOVA_WIN_VKEY_TAB || vkey == KOVA_WIN_VKEY_ESC);
                    bool is_mod_edit = ((mods & (KOVA_WIN_MOD_SHIFT | KOVA_WIN_MOD_ALT)) != 0) &&
                                       (vkey == KOVA_WIN_VKEY_ENTER || vkey == KOVA_WIN_VKEY_BACKSPACE);
                    if (!composing && (has_ctrl_cmd || is_nav_key || is_mod_edit)) {
                        if (vkey != 0) {
                            kova_win_event_c_t ev{};
                            ev.kind = KOVA_WIN_EV_KEYDOWN;
                            ev.key_code = vkey;
                            ev.mods = mods;
                            win->queue.push(ev);
                        }
                        return nil;
                    }
                    /* Let KovaTextInputView (<NSTextInputClient>) handle plain text, IME, Enter, Backspace, Delete. */
                    return e;
                }
                return e;
            }];

            win->width_px = (uint32_t)std::max(1L, std::lround(bounds.size.width * actual_sc));
            win->height_px = (uint32_t)std::max(1L, std::lround(bounds.size.height * actual_sc));
            win->scale = (float)actual_sc;
            queue_resize(win);
            auto changed = ^(NSNotification*) {
                auto& q = win->queue;
                for (auto i=q.tail; i!=q.head; i=(i+1)%kEvCap)
                    if (q.items[i].kind == KOVA_WIN_EV_THEME_CHANGE) return;
                q.push({KOVA_WIN_EV_THEME_CHANGE});
                kova_win_wake(win);
            };
            win->colors_monitor = [NSNotificationCenter.defaultCenter
                addObserverForName:NSSystemColorsDidChangeNotification object:nil
                queue:NSOperationQueue.mainQueue usingBlock:changed];
            win->accessibility_monitor = [NSWorkspace.sharedWorkspace.notificationCenter
                addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification object:nil
                queue:NSOperationQueue.mainQueue usingBlock:changed];
            return win;
        } catch (...) {
            kova_win_destroy(win);
            return NULL;
        }
    }
}

kova_win_shell_t* kova_win_create(const uint8_t* title_utf8, size_t title_len,
                                  uint32_t width_px, uint32_t height_px) {
    return create_window_impl(nullptr, title_utf8, title_len, width_px, height_px, 0);
}

kova_win_shell_t* kova_win_create_owned(kova_win_shell_t* owner, const uint8_t* title_utf8,
                                        size_t title_len, uint32_t width_px, uint32_t height_px,
                                        uint32_t flags) {
    return create_window_impl(owner, title_utf8, title_len, width_px, height_px, flags);
}

void kova_win_focus(kova_win_shell_t* win) {
    if (!win || !win->window) return;
    @autoreleasepool {
        if (win->window.miniaturized) [win->window deminiaturize:nil];
        [win->window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }
}

void kova_win_set_topmost(kova_win_shell_t* win, bool topmost) {
    if (!win || !win->window) return;
    @autoreleasepool {
        win->window.level = topmost ? NSFloatingWindowLevel : NSNormalWindowLevel;
    }
}

void kova_win_set_visible(kova_win_shell_t* win, bool visible) {
    if (!win || !win->window) return;
    @autoreleasepool {
        if (visible) {
            [win->window makeKeyAndOrderFront:nil];
            [NSApp activateIgnoringOtherApps:YES];
        } else {
            [win->window orderOut:nil];
        }
    }
}

bool kova_win_is_visible(const kova_win_shell_t* win) {
    return win && win->window && win->window.visible;
}

void kova_win_set_pos(kova_win_shell_t*, int32_t, int32_t) {}

bool kova_win_get_work_area(kova_win_shell_t* win, int32_t* out_x, int32_t* out_y,
                            int32_t* out_w, int32_t* out_h) {
    @autoreleasepool {
        NSScreen* screen = (win && win->window && win->window.screen)
            ? win->window.screen : NSScreen.mainScreen;
        if (!screen) return false;
        NSRect vis = screen.visibleFrame;
        CGFloat sc = screen.backingScaleFactor > 0.0 ? screen.backingScaleFactor : 1.0;
        if (out_x) *out_x = (int32_t)std::lround(vis.origin.x * sc);
        if (out_y) *out_y = (int32_t)std::lround(vis.origin.y * sc);
        if (out_w) *out_w = (int32_t)std::lround(vis.size.width * sc);
        if (out_h) *out_h = (int32_t)std::lround(vis.size.height * sc);
        return true;
    }
}

bool kova_win_tray_create(kova_win_shell_t*, const uint8_t*, size_t, const uint8_t*, uint32_t, uint32_t) { return false; }
bool kova_win_tray_set_tooltip(kova_win_shell_t*, const uint8_t*, size_t) { return false; }
bool kova_win_tray_set_icon_rgba(kova_win_shell_t*, const uint8_t*, uint32_t, uint32_t) { return false; }
bool kova_win_tray_get_anchor_rect(kova_win_shell_t*, int32_t*, int32_t*, int32_t*, int32_t*) { return false; }
void kova_win_tray_destroy(kova_win_shell_t*) {}

bool kova_win_has_events(const kova_win_shell_t* win) {
    return win && (win->queue.head != win->queue.tail || win->resize_pending);
}

void kova_win_destroy(kova_win_shell_t* win) {
    if (!win) return;
    if (win->automation) win->automation->flush(win->scale);
    @autoreleasepool {
        if (win->window && win->window.parentWindow) {
            [win->window.parentWindow removeChildWindow:win->window];
        }
        if (win->colors_monitor) [NSNotificationCenter.defaultCenter removeObserver:win->colors_monitor];
        if (win->accessibility_monitor)
            [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:win->accessibility_monitor];
        if (win->tracking && win->host) {
            NSView* view = (__bridge NSView*)win->host->native_view();
            [view removeTrackingArea:win->tracking];
            win->tracking = nil;
        }
        if (win->local_monitor) {
            [NSEvent removeMonitor:win->local_monitor];
            win->local_monitor = nil;
        }
        if (win->host) {
            win->host->bind_text_input(shell::canvas, nullptr);
            win->host->set_gpu_view(shell::canvas, nullptr);
            win->host->close_window();
            win->host.reset();
        }
        win->gpu_renderer = nullptr;
        win->gpu_host.reset();
        win->window = nil;
        for (uint32_t i = 0; i < kova_win_shell::kSurfaceCount; ++i) {
            if (win->surfaces[i]) { CFRelease(win->surfaces[i]); win->surfaces[i] = NULL; }
        }
        delete win;
    }
}

void kova_win_set_title(kova_win_shell_t* win, const uint8_t* title_utf8, size_t title_len) {
    if (!win || !win->window || (!title_utf8 && title_len)) return;
    @autoreleasepool {
        NSString* t = !title_len ? @"" : [[NSString alloc] initWithBytes:title_utf8 length:title_len encoding:NSUTF8StringEncoding];
        if (t) win->window.title = t;
    }
}


void kova_win_sync_generic_chrome(kova_win_shell_t* s, float w, float h, bool dark,
                                  const uint8_t* title, size_t len) try {
    if (!s || (!title && len) || len > INT_MAX || !(w > 0 && h > 0) ||
        !std::isfinite(w) || !std::isfinite(h)) return;
    kova::ui::FrameArena arena(4096 + len);
    shell::generic_layout(arena, w, h, dark, title, len);
    @autoreleasepool {
        s->host->apply(arena.seal());
        kova_win_set_title(s, title, len);
    }
} catch (...) {}

static void drain_host_events(kova_win_shell_t* win) {
    if (!win || !win->host) return;
    while (auto hev = win->host->next_desktop_event()) {
        if (hev->kind == MacOsEventKind::CloseRequested) {

            kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_CLOSE;
            win->queue.push(ev);
        } else if (hev->kind == MacOsEventKind::Resize && hev->backing_w > 0 && hev->backing_h > 0) {
            win->width_px = hev->backing_w;
            win->height_px = hev->backing_h;
            win->scale = hev->backing_scale > 0.1f ? hev->backing_scale : 1.0f;
            queue_resize(win);
            shell::layout(*win->host, win->width_px/win->scale, win->height_px/win->scale, false);
        } else if (hev->kind == MacOsEventKind::Focus || hev->kind == MacOsEventKind::Blur) {
            kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_FOCUS;
            ev.key_code = hev->kind == MacOsEventKind::Focus;
            win->queue.push(ev);
        }
    }
}

bool kova_win_wake(kova_win_shell_t* win) {
    if (!win) return false;
    @autoreleasepool {
        NSEvent* event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
            location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
            context:nil subtype:0 data1:0 data2:0];
        if (!event || !NSApp) return false;
        [NSApp postEvent:event atStart:NO];
        return true;
    }
}

bool kova_win_wait_events(kova_win_shell_t* win, uint32_t timeout_ms) {
    if (!win) return false;
    @autoreleasepool {
        drain_host_events(win);
        if (win->automation) {
            timeout_ms = std::min(timeout_ms, 16u);
            win->automation->advance(win);
        }
        NSDate* limit = timeout_ms == 0 || win->queue.head != win->queue.tail
            ? [NSDate distantPast]
            : [NSDate dateWithTimeIntervalSinceNow:(double)timeout_ms / 1000.0];
        NSEvent* ev = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:limit inMode:NSDefaultRunLoopMode dequeue:YES];
        bool any = false;
        while (ev) {
            any = true;
            [NSApp sendEvent:ev];
            ev = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate distantPast] inMode:NSDefaultRunLoopMode dequeue:YES];
        }
        [NSApp updateWindows];
        drain_host_events(win);
        if (win->automation) {
            win->automation->advance(win);
            win->automation->flush(win->scale);
        }
        return any || (win->queue.head != win->queue.tail);
    }
}

bool kova_win_poll_event(kova_win_shell_t* win, kova_win_event_c_t* out_ev) {
    if (!win || !out_ev) return false;
    drain_host_events(win);
    if (win->queue.head == win->queue.tail && win->automation && win->automation->resume_on_drain)
        win->automation->advance(win);
    return win->queue.pop(out_ev);
}

bool kova_win_poll_resize(kova_win_shell_t* win, uint32_t* out_w_px, uint32_t* out_h_px, float* out_scale) {
    if (!win || !win->resize_pending) return false;
    win->resize_pending = false;
    if (out_w_px) *out_w_px = win->width_px;
    if (out_h_px) *out_h_px = win->height_px;
    if (out_scale) *out_scale = win->scale;
    return true;
}

bool kova_win_present_subrect_dirty(kova_win_shell_t* win, const uint8_t* fb_rgba, uint32_t fb_w_px,
                                    uint32_t fb_h_px, uint32_t src_x_px, uint32_t src_y_px,
                                    uint32_t rect_w_px, uint32_t rect_h_px,
                                    uint32_t dirty_y0_px, uint32_t dirty_y1_px) {
    if (!win || !win->host || !win->gpu_renderer || !win->gpu_host || !fb_rgba ||
        fb_w_px == 0 || fb_h_px == 0 || rect_w_px == 0 || rect_h_px == 0 ||
        (uint64_t)src_x_px + (uint64_t)rect_w_px > (uint64_t)fb_w_px ||
        (uint64_t)src_y_px + (uint64_t)rect_h_px > (uint64_t)fb_h_px) {
        return false;
    }
    @autoreleasepool {
        /* Match GpuMount::present()'s exact GpuViewport::from_logical(std::ceil) dimensions so frames are never dropped. */
        uint32_t target_w = rect_w_px;
        uint32_t target_h = rect_h_px;
        NSView* canvas = (__bridge NSView*)win->host->native_view_of(shell::canvas);
        if (canvas) {
            const CGFloat sc = canvas.window ? canvas.window.backingScaleFactor
                                             : (win->window ? win->window.backingScaleFactor : 1.0);
            const auto vp = GpuViewport::from_logical((float)canvas.bounds.size.width,
                                                      (float)canvas.bounds.size.height,
                                                      (float)(sc > 0.0 ? sc : 1.0));
            if (vp.pixel_width > 0 && vp.pixel_height > 0) {
                target_w = vp.pixel_width;
                target_h = vp.pixel_height;
            }
        }
        if (!ensure_iosurfaces(win, target_w, target_h)) return false;

        const uint32_t copy_w = std::min(rect_w_px, target_w);
        const uint32_t copy_h = std::min(rect_h_px, target_h);
        if (win->origin_x != src_x_px || win->origin_y != src_y_px ||
            win->copy_w != copy_w || win->copy_h != copy_h) {
            for (auto& ready : win->surf_initialized) ready = false;
            win->origin_x = src_x_px;
            win->origin_y = src_y_px;
            win->copy_w = copy_w;
            win->copy_h = copy_h;
        }
        const auto [local_y0, local_y1] = dirty_rows(src_y_px, copy_h, dirty_y0_px, dirty_y1_px);

        /* Pick an unreferenced surface from the 3-surface ring so we never overwrite a live front buffer or in-flight frame. */
        uint32_t idx = (win->last_surf_idx + 1u) % kova_win_shell::kSurfaceCount;
        bool picked = false;
        for (uint32_t k = 1u; k <= kova_win_shell::kSurfaceCount; ++k) {
            const uint32_t cand = (win->last_surf_idx + k) % kova_win_shell::kSurfaceCount;
            if (!IOSurfaceIsInUse(win->surfaces[cand])) {
                idx = cand;
                picked = true;
                break;
            }
        }
        if (!picked) return false; // all surfaces are still in flight
        IOSurfaceRef surf = win->surfaces[idx];

        uint32_t copy_y0 = 0u;
        uint32_t copy_y1 = copy_h;
        if (win->surf_initialized[idx]) {
            copy_y0 = local_y0;
            copy_y1 = local_y1;
            if (win->pending_y1[idx] > win->pending_y0[idx]) {
                copy_y0 = std::min(copy_y0, win->pending_y0[idx]);
                copy_y1 = std::max(copy_y1, win->pending_y1[idx]);
            }
            if (copy_y1 > copy_h) copy_y1 = copy_h;
        }

        if (IOSurfaceLock(surf, 0, NULL) != kIOReturnSuccess) {
            win->surf_initialized[idx] = false;
            return false;
        }
        uint8_t* dst = (uint8_t*)IOSurfaceGetBaseAddress(surf);
        size_t dst_stride = IOSurfaceGetBytesPerRow(surf);
        size_t src_stride = (size_t)fb_w_px * 4u;
        if (!dst || dst_stride < (size_t)target_w * 4u) {
            IOSurfaceUnlock(surf, 0, NULL);
            win->surf_initialized[idx] = false;
            return false;
        }
        if (copy_y1 > copy_y0) {
            const uint8_t* src_base = fb_rgba + (size_t)(src_y_px + copy_y0) * src_stride + (size_t)src_x_px * 4u;
            kova_win_rgba_to_bgra_rows(
                src_base, src_stride,
                dst + (size_t)copy_y0 * dst_stride, dst_stride,
                copy_w, copy_y1 - copy_y0);
            /* Zero-fill any 1px fractional-scale ceiling pad along right edge. */
            if (target_w > copy_w) {
                const size_t pad_bytes = (size_t)(target_w - copy_w) * 4u;
                const size_t x_off = (size_t)copy_w * 4u;
                for (uint32_t y = copy_y0; y < copy_y1; ++y) {
                    memset(dst + (size_t)y * dst_stride + x_off, 0, pad_bytes);
                }
            }
        }
        /* Zero-fill any 1px fractional-scale ceiling pad along bottom edge on first fill. */
        if (!win->surf_initialized[idx] && target_h > copy_h) {
            const size_t row_bytes = (size_t)target_w * 4u;
            for (uint32_t y = copy_h; y < target_h; ++y) {
                memset(dst + (size_t)y * dst_stride, 0, row_bytes);
            }
        }
        IOSurfaceUnlock(surf, 0, NULL);

        win->last_surf_idx = idx;
        win->surf_initialized[idx] = true;
        win->pending_y0[idx] = copy_h;
        win->pending_y1[idx] = 0u;
        for (uint32_t j = 0; j < kova_win_shell::kSurfaceCount; ++j) {
            if (j == idx || !win->surf_initialized[j]) continue;
            if (win->pending_y1[j] > win->pending_y0[j]) {
                win->pending_y0[j] = std::min(win->pending_y0[j], local_y0);
                win->pending_y1[j] = std::max(win->pending_y1[j], local_y1);
            } else {
                win->pending_y0[j] = local_y0;
                win->pending_y1[j] = local_y1;
            }
        }

        // MacGpuSurface increments the IOSurface use count. Only published frames
        // may own a wrapper, or the ring would permanently mark every slot busy.
        win->gpu_renderer->publish_surface(kova::ui_host::macos_gpu_surface(surf));
        win->gpu_host->request_frame();
        (void)win->host->present_gpu_frames();
        if (auto* a = win->automation.get()) {
            if (!a->first_present_ms) {
                a->first_present_ms = kova_win_monotonic_ms();
                if (!a->started_events) a->max_elapsed_ms = 0;
            }
            if (a->recorder) {
                a->recorder->capture(a->first_present_ms, fb_rgba, src_stride, src_x_px, src_y_px,
                                     rect_w_px, rect_h_px, dirty_y0_px, dirty_y1_px);
                a->flush(win->scale);
            }
        }
        return true;
    }
}

void kova_win_set_ime_caret_rect(kova_win_shell_t* win, float x, float y, float w, float h) {
    if (!win) return;
    const kova::ui::Rect next = {x, y, w > 1.0f ? w : 2.0f, h > 1.0f ? h : 16.0f};
    const bool changed = (fabsf(next.x - win->ime_caret.x) > 0.5f ||
                          fabsf(next.y - win->ime_caret.y) > 0.5f ||
                          fabsf(next.w - win->ime_caret.w) > 0.5f ||
                          fabsf(next.h - win->ime_caret.h) > 0.5f);
    win->ime_caret = next;
    if (changed && win->host) {
        @autoreleasepool {
            NSView* canvas = (__bridge NSView*)win->host->native_view_of(shell::canvas);
            if (canvas && canvas.inputContext) {
                [canvas.inputContext invalidateCharacterCoordinates];
            }
        }
    }
}

static NSString* rich_type(int kind) {
    if (kind == 0) return NSPasteboardTypeString;
    if (kind == 1) return NSPasteboardTypeHTML;
    return kind == 2 ? @"public.comma-separated-values-text" : nil;
}

int32_t kova_win_clipboard_set_rich(const char* plain, size_t pn, const char* html, size_t hn,
                                    const char* csv, size_t cn) {
    @autoreleasepool {
        const char* values[] = {plain, html, csv};
        size_t lengths[] = {pn, hn, cn};
        NSPasteboardItem* item = [[NSPasteboardItem alloc] init];
        for (int i = 0; i < 3; ++i) {
            if (!values[i] && lengths[i]) return 0;
            NSString* s = [[NSString alloc] initWithBytes:values[i] length:lengths[i] encoding:NSUTF8StringEncoding];
            if (!s || ![item setString:s forType:rich_type(i)]) return 0;
        }
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        return [pb writeObjects:@[item]];
    }
}

int32_t kova_win_clipboard_get_format(int32_t kind, char* out, size_t cap, size_t* len) {
    @autoreleasepool {
        if (!len) return 0;
        *len = 0;
        if (!rich_type(kind)) return 0;
        NSString* s = [[NSPasteboard generalPasteboard] stringForType:rich_type(kind)];
        NSData* data = [s dataUsingEncoding:NSUTF8StringEncoding];
        if (!data) return 0;
        *len = data.length;
        if (out && cap < *len) return 0;
        if (out && *len) memcpy(out,data.bytes,*len);
        return 1;
    }
}

void kova_win_clipboard_copy(const uint8_t* utf8, size_t len) {
    if (!utf8 || len == 0) return;
    @autoreleasepool {
        NSString* s = [[NSString alloc] initWithBytes:utf8 length:len encoding:NSUTF8StringEncoding];
        if (!s) return;
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:s forType:NSPasteboardTypeString];
    }
}

size_t kova_win_clipboard_paste(uint8_t* out_buf, size_t cap) {

    @autoreleasepool {
        NSString* s = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
        if (!s || s.length == 0) return 0;
        const char* utf8 = s.UTF8String;
        if (!utf8) return 0;
        if (!out_buf) return strlen(utf8);
        size_t n = clamp_utf8_len(utf8, strlen(utf8), cap);
        memcpy(out_buf, utf8, n);
        return n;
    }
}

void kova_win_set_cursor(kova_win_shell_t* win, uint32_t kind) {
    if (!win) return;
    switch (kind) {
    case KOVA_WIN_CURSOR_POINTER: win->cursor = NSCursor.pointingHandCursor; break;
    case KOVA_WIN_CURSOR_TEXT: win->cursor = NSCursor.IBeamCursor; break;
    case KOVA_WIN_CURSOR_RESIZE_EW: win->cursor = NSCursor.resizeLeftRightCursor; break;
    case KOVA_WIN_CURSOR_RESIZE_NS: win->cursor = NSCursor.resizeUpDownCursor; break;
    case KOVA_WIN_CURSOR_MOVE: win->cursor = NSCursor.openHandCursor; break;
    case KOVA_WIN_CURSOR_NOT_ALLOWED: win->cursor = NSCursor.operationNotAllowedCursor; break;
    default: win->cursor = NSCursor.arrowCursor; break;
    }
    NSView* root = (__bridge NSView*)win->host->native_view();
    NSPoint point = [root convertPoint:win->window.mouseLocationOutsideOfEventStream fromView:nil];
    if (NSPointInRect(point, root.bounds)) [win->cursor set];
}
