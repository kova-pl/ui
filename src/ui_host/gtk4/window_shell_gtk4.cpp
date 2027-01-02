#include "kova/pal/kova_window_shell.h"
#include "kova/ui_host/gtk4_host.hpp"
#include "../window_scene.hpp"

#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#include <cairo.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <vector>

extern "C" void kova_os_caps_init_gtk4(void);

namespace {

constexpr uint32_t kEvCap = 512;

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

    bool empty() const { return head == tail; }
};

size_t clamp_utf8_len(const char* s, size_t n, size_t cap) {
    if (n <= cap) return n;
    size_t len = cap;
    while (len > 0 && ((static_cast<uint8_t>(s[len]) & 0xc0u) == 0x80u)) --len;
    return len;
}

bool is_headless_env() noexcept {
    const char* h = std::getenv("KOVA_HEADLESS");
    if (h && h[0] == '1' && h[1] == '\0') return true;
    const char* d = std::getenv("DISPLAY");
    const char* w = std::getenv("WAYLAND_DISPLAY");
    return !(d && d[0] != '\0') && !(w && w[0] != '\0');
}

bool ensure_gtk_ready() noexcept {
    if (is_headless_env()) return false;
    if (!gtk_init_check()) return false;
    if (!gdk_display_get_default()) return false;
    static std::atomic<bool> caps_inited{false};
    if (!caps_inited.exchange(true, std::memory_order_acq_rel)) {
        kova_os_caps_init_gtk4();
    }
    return true;
}

bool has_dbus_session() noexcept {
    const char* addr = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    return addr && addr[0] != '\0';
}

kova::ui_host::Gtk4Appearance query_portal_appearance() noexcept {
    if (!has_dbus_session()) return {};
    try {
        auto backend = kova::ui_host::make_gtk4_portal_backend(nullptr);
        if (!backend) return {};
        const auto s = backend->read_settings("org.freedesktop.appearance");
        if (s.status != kova::ui_host::Gtk4PortalStatus::Success) return {};
        kova::ui_host::Gtk4Appearance out{};
        if (auto it = s.values.find("color-scheme"); it != s.values.end()) {
            if (const auto* sc = std::get_if<uint32_t>(&it->second)) {
                if (*sc == 1) out.color_scheme = kova::ui_host::Gtk4ColorScheme::Dark;
                else if (*sc == 2) out.color_scheme = kova::ui_host::Gtk4ColorScheme::Light;
            }
        }
        if (auto it = s.values.find("accent-color"); it != s.values.end()) {
            if (const auto* rgb = std::get_if<std::array<double, 3>>(&it->second)) {
                if (std::ranges::all_of(*rgb, [](double c) { return std::isfinite(c) && c >= 0.0 && c <= 1.0; })) {
                    out.accent_color = *rgb;
                }
            }
        }
        if (auto it = s.values.find("contrast"); it != s.values.end()) {
            if (const auto* ct = std::get_if<uint32_t>(&it->second)) out.high_contrast = (*ct == 1);
        }
        if (auto it = s.values.find("reduced-motion"); it != s.values.end()) {
            if (const auto* rm = std::get_if<uint32_t>(&it->second)) out.reduced_motion = (*rm == 1);
        }
        return out;
    } catch (...) {
        return {};
    }
}

uint32_t translate_mods(GdkModifierType state) noexcept {
    uint32_t m = 0;
    if (state & GDK_SHIFT_MASK) m |= KOVA_WIN_MOD_SHIFT;
    if (state & GDK_CONTROL_MASK) m |= KOVA_WIN_MOD_CTRL;
    if (state & GDK_ALT_MASK) m |= KOVA_WIN_MOD_ALT;
    if (state & (GDK_SUPER_MASK | GDK_META_MASK)) m |= KOVA_WIN_MOD_SUPER;
    return m;
}

uint32_t translate_keyval(guint keyval) noexcept {
    switch (keyval) {
    case GDK_KEY_Return:
    case GDK_KEY_KP_Enter:
    case GDK_KEY_ISO_Enter:
        return KOVA_WIN_VKEY_ENTER;
    case GDK_KEY_Tab:
    case GDK_KEY_ISO_Left_Tab:
    case GDK_KEY_KP_Tab:
        return KOVA_WIN_VKEY_TAB;
    case GDK_KEY_Escape:
        return KOVA_WIN_VKEY_ESC;
    case GDK_KEY_BackSpace:
        return KOVA_WIN_VKEY_BACKSPACE;
    case GDK_KEY_Delete:
    case GDK_KEY_KP_Delete:
        return KOVA_WIN_VKEY_DELETE;
    case GDK_KEY_Home:
    case GDK_KEY_KP_Home:
        return KOVA_WIN_VKEY_HOME;
    case GDK_KEY_End:
    case GDK_KEY_KP_End:
        return KOVA_WIN_VKEY_END;
    case GDK_KEY_Page_Up:
    case GDK_KEY_KP_Page_Up:
        return KOVA_WIN_VKEY_PAGE_UP;
    case GDK_KEY_Page_Down:
    case GDK_KEY_KP_Page_Down:
        return KOVA_WIN_VKEY_PAGE_DOWN;
    case GDK_KEY_Left:
    case GDK_KEY_KP_Left:
        return KOVA_WIN_VKEY_LEFT;
    case GDK_KEY_Right:
    case GDK_KEY_KP_Right:
        return KOVA_WIN_VKEY_RIGHT;
    case GDK_KEY_Up:
    case GDK_KEY_KP_Up:
        return KOVA_WIN_VKEY_UP;
    case GDK_KEY_Down:
    case GDK_KEY_KP_Down:
        return KOVA_WIN_VKEY_DOWN;
    case GDK_KEY_F1: return KOVA_WIN_VKEY_F1;
    case GDK_KEY_F2: return KOVA_WIN_VKEY_F2;
    case GDK_KEY_F3: return KOVA_WIN_VKEY_F3;
    case GDK_KEY_F4: return KOVA_WIN_VKEY_F4;
    case GDK_KEY_F5: return KOVA_WIN_VKEY_F5;
    case GDK_KEY_F6: return KOVA_WIN_VKEY_F6;
    case GDK_KEY_F7: return KOVA_WIN_VKEY_F7;
    case GDK_KEY_F8: return KOVA_WIN_VKEY_F8;
    case GDK_KEY_F9: return KOVA_WIN_VKEY_F9;
    case GDK_KEY_F10: return KOVA_WIN_VKEY_F10;
    case GDK_KEY_F11: return KOVA_WIN_VKEY_F11;
    case GDK_KEY_F12: return KOVA_WIN_VKEY_F12;
    case GDK_KEY_Back: return KOVA_WIN_VKEY_BROWSER_BACK;
    case GDK_KEY_Forward: return KOVA_WIN_VKEY_BROWSER_FORWARD;
    case GDK_KEY_Refresh:
    case GDK_KEY_Reload:
        return KOVA_WIN_VKEY_BROWSER_REFRESH;
    case GDK_KEY_Search: return KOVA_WIN_VKEY_BROWSER_SEARCH;
    case GDK_KEY_HomePage: return KOVA_WIN_VKEY_BROWSER_HOME;
    case GDK_KEY_AudioPlay:
    case GDK_KEY_AudioPause:
        return KOVA_WIN_VKEY_MEDIA_PLAY_PAUSE;
    case GDK_KEY_AudioNext: return KOVA_WIN_VKEY_MEDIA_NEXT_TRACK;
    case GDK_KEY_AudioPrev: return KOVA_WIN_VKEY_MEDIA_PREV_TRACK;
    default:
        break;
    }
    if (keyval >= 0x20u && keyval <= 0x7eu) {
        return static_cast<uint32_t>(keyval);
    }
    return 0;
}

uint32_t translate_mouse_button(guint gtk_btn) noexcept {
    switch (gtk_btn) {
    case GDK_BUTTON_PRIMARY: return KOVA_WIN_MOUSE_LEFT;
    case GDK_BUTTON_SECONDARY: return KOVA_WIN_MOUSE_RIGHT;
    case GDK_BUTTON_MIDDLE: return KOVA_WIN_MOUSE_MIDDLE;
    case 8: return KOVA_WIN_MOUSE_X1;
    case 9: return KOVA_WIN_MOUSE_X2;
    default:
        if (gtk_btn >= 10) return KOVA_WIN_MOUSE_EXTRA_BASE + (gtk_btn - 10u);
        return KOVA_WIN_MOUSE_LEFT;
    }
}

float widget_scale_factor(GtkWidget* w) noexcept {
    if (!w) return 1.0f;
#if GTK_CHECK_VERSION(4, 12, 0)
    if (GtkNative* nat = gtk_widget_get_native(w)) {
        if (GdkSurface* sf = gtk_native_get_surface(nat)) {
            const double ds = gdk_surface_get_scale(sf);
            if (std::isfinite(ds) && ds > 0.1) return static_cast<float>(ds);
        }
    }
#endif
    const int sc = gtk_widget_get_scale_factor(w);
    return static_cast<float>(sc > 0 ? sc : 1);
}

// Convert tightly packed RGBA8 rows into Cairo CAIRO_FORMAT_ARGB32 (little-endian BGRA premultiplied).
void rgba_to_cairo_argb32_rows(const uint8_t* src_rgba, size_t src_stride,
                               uint8_t* dst_argb, size_t dst_stride,
                               uint32_t width_px, uint32_t rows) noexcept {
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t* s = src_rgba + size_t(y) * src_stride;
        auto* d = reinterpret_cast<uint32_t*>(dst_argb + size_t(y) * dst_stride);
        for (uint32_t x = 0; x < width_px; ++x) {
            const uint8_t r = s[0];
            const uint8_t g = s[1];
            const uint8_t b = s[2];
            const uint8_t a = s[3];
            s += 4;
            if (a == 255u) {
                d[x] = 0xff000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
            } else if (a == 0u) {
                d[x] = 0u;
            } else {
                const uint32_t pr = (uint32_t(r) * a + 127u) / 255u;
                const uint32_t pg = (uint32_t(g) * a + 127u) / 255u;
                const uint32_t pb = (uint32_t(b) * a + 127u) / 255u;
                d[x] = (uint32_t(a) << 24) | (pr << 16) | (pg << 8) | pb;
            }
        }
    }
}

struct ClipboardCache {
    std::mutex mu;
    bool has_plain = false;
    bool has_rich = false;
    bool has_files = false;
    bool files_is_cut = false;
    std::string plain;
    std::string html;
    std::string csv;
    std::string files_nul;
};

ClipboardCache& clipboard_cache() {
    static ClipboardCache cache;
    return cache;
}

bool read_remote_clipboard_bytes(GdkClipboard* cb, const char* const* mime_types,
                                 std::string& out_data, uint32_t timeout_ms = 150) {
    if (!cb || !mime_types || !mime_types[0]) return false;
    GMainContext* ctx = g_main_context_default();
    if (!g_main_context_acquire(ctx)) return false;
    struct CtxGuard {
        GMainContext* c;
        ~CtxGuard() { g_main_context_release(c); }
    } guard{ctx};

    struct ReadState {
        bool done = false;
        bool ok = false;
        std::string data;
    };
    auto state = std::make_shared<ReadState>();
    auto* holder = new std::shared_ptr<ReadState>(state);
    GCancellable* canc = g_cancellable_new();

    gdk_clipboard_read_async(
        cb, const_cast<const char**>(mime_types), G_PRIORITY_DEFAULT, canc,
        +[](GObject* src, GAsyncResult* res, gpointer user_data) {
            std::unique_ptr<std::shared_ptr<ReadState>> sp(
                static_cast<std::shared_ptr<ReadState>*>(user_data));
            auto& st = **sp;
            const char* out_mime = nullptr;
            GError* err = nullptr;
            GInputStream* stream = gdk_clipboard_read_finish(GDK_CLIPBOARD(src), res, &out_mime, &err);
            if (err) g_error_free(err);
            if (stream) {
                char buf[4096];
                gssize n = 0;
                while ((n = g_input_stream_read(stream, buf, sizeof(buf), nullptr, nullptr)) > 0) {
                    st.data.append(buf, size_t(n));
                    if (st.data.size() >= 16u * 1024u * 1024u) break;
                }
                g_input_stream_close(stream, nullptr, nullptr);
                g_object_unref(stream);
                st.ok = true;
            }
            st.done = true;
        },
        holder);

    const uint64_t deadline = kova_win_monotonic_ms() + timeout_ms;
    while (!state->done && kova_win_monotonic_ms() < deadline) {
        if (!g_main_context_iteration(ctx, FALSE)) {
            kova_win_sleep_ms(2);
        }
    }
    if (!state->done) {
        g_cancellable_cancel(canc);
        for (int i = 0; i < 8 && !state->done; ++i) {
            g_main_context_iteration(ctx, FALSE);
        }
    }
    g_object_unref(canc);
    if (state->ok) {
        out_data = std::move(state->data);
        return true;
    }
    return false;
}

bool parse_uri_list_files(std::string_view raw, std::string& out_nul, bool& out_is_cut, bool gnome_format) {
    out_nul.clear();
    out_is_cut = false;
    size_t pos = 0;
    bool first_line = true;
    while (pos < raw.size()) {
        size_t end = raw.find('\n', pos);
        if (end == std::string_view::npos) end = raw.size();
        std::string_view line = raw.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        pos = (end < raw.size()) ? (end + 1) : raw.size();
        if (line.empty()) continue;
        if (gnome_format && first_line) {
            first_line = false;
            if (line == "cut") { out_is_cut = true; continue; }
            if (line == "copy") { out_is_cut = false; continue; }
        }
        first_line = false;
        if (line.front() == '#') continue;
        std::string uri(line);
        GFile* gf = (uri.rfind("file://", 0) == 0)
            ? g_file_new_for_uri(uri.c_str())
            : g_file_new_for_path(uri.c_str());
        if (gf) {
            gchar* path = g_file_get_path(gf);
            if (path && path[0] != '\0') {
                out_nul.append(path);
                out_nul.push_back('\0');
            }
            g_free(path);
            g_object_unref(gf);
        }
    }
    return !out_nul.empty();
}

} // namespace

struct kova_win_shell {
    std::unique_ptr<kova::ui_host::Gtk4NativeHost> host;
    GtkWidget* window = nullptr;
    GtkWidget* drawing_area = nullptr;
    GtkIMContext* im_ctx = nullptr;
    GMainContext* main_ctx = nullptr;
    cairo_surface_t* fb_surface = nullptr;
    uint32_t fb_surf_w = 0;
    uint32_t fb_surf_h = 0;
    uint32_t fb_src_x = 0;
    uint32_t fb_src_y = 0;
    EvRing queue;
    std::deque<std::string> dropped_files;
    std::atomic<bool> woken{false};
    uint32_t width_px = 0;
    uint32_t height_px = 0;
    float scale = 1.0f;
    bool resize_pending = false;
    bool visible = false;
    bool topmost = false;
    bool dark_mode = false;
    uint32_t backdrop_kind = KOVA_WIN_BACKDROP_NONE;
    int32_t pos_x = 0;
    int32_t pos_y = 0;
    float last_mouse_x = 0.0f;
    float last_mouse_y = 0.0f;
    bool composing = false;
    uint64_t present_count = 0;
    gulong settings_handlers[3] = {0, 0, 0};
};

namespace {

void push_utf8_event(kova_win_shell_t* win, uint32_t kind, std::string_view text, uint32_t cursor) {
    do {
        kova_win_event_c_t ev{};
        ev.kind = kind;
        ev.utf8_len = uint32_t(clamp_utf8_len(text.data(), text.size(), sizeof(ev.utf8_bytes)));
        ev.preedit_cursor = std::min(cursor, ev.utf8_len);
        if (ev.utf8_len) std::memcpy(ev.utf8_bytes, text.data(), ev.utf8_len);
        win->queue.push(ev);
        text.remove_prefix(ev.utf8_len);
    } while (kind == KOVA_WIN_EV_TEXT && !text.empty());
}

void queue_resize(kova_win_shell_t* win) {
    win->resize_pending = true;
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_RESIZE;
    ev.width_px = win->width_px;
    ev.height_px = win->height_px;
    ev.scale = win->scale;
    win->queue.push(ev);
}

void push_theme_change_dedup(kova_win_shell_t* win) {
    if (!win) return;
    auto& q = win->queue;
    for (uint32_t i = q.tail; i != q.head; i = (i + 1u) % kEvCap) {
        if (q.items[i].kind == KOVA_WIN_EV_THEME_CHANGE) return;
    }
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_THEME_CHANGE;
    q.push(ev);
    kova_win_wake(win);
}

void on_draw(GtkDrawingArea*, cairo_t* cr, int, int, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win || !win->fb_surface || !cr) return;
    const double sc = std::max(0.1, double(win->scale));
    cairo_save(cr);
    cairo_scale(cr, 1.0 / sc, 1.0 / sc);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, win->fb_surface, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_FAST);
    cairo_paint(cr);
    cairo_restore(cr);
}

gboolean on_close_request(GtkWindow*, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (win) {
        kova_win_event_c_t ev{};
        ev.kind = KOVA_WIN_EV_CLOSE;
        win->queue.push(ev);
    }
    // Keep the window alive until the caller invokes kova_win_destroy().
    return TRUE;
}

void on_is_active_notify(GObject* obj, GParamSpec*, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win) return;
    const bool active = gtk_window_is_active(GTK_WINDOW(obj)) != FALSE;
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_FOCUS;
    ev.key_code = active ? 1u : 0u;
    win->queue.push(ev);
    if (win->im_ctx) {
        if (active) gtk_im_context_focus_in(win->im_ctx);
        else gtk_im_context_focus_out(win->im_ctx);
    }
}

void on_area_resize(GtkDrawingArea* area, int width, int height, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win || width <= 0 || height <= 0) return;
    const float sc = widget_scale_factor(GTK_WIDGET(area));
    const uint32_t phys_w = uint32_t(std::max<long>(1L, std::lround(double(width) * sc)));
    const uint32_t phys_h = uint32_t(std::max<long>(1L, std::lround(double(height) * sc)));
    if (phys_w != win->width_px || phys_h != win->height_px || std::fabs(sc - win->scale) > 0.001f) {
        win->width_px = phys_w;
        win->height_px = phys_h;
        win->scale = sc;
        queue_resize(win);
        if (win->host) {
            try {
                kova::ui_host::shell::layout(*win->host, float(width), float(height), false);
            } catch (...) {}
        }
    }
}

void on_motion_enter(GtkEventControllerMotion* ctrl, double x, double y, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win) return;
    win->last_mouse_x = float(x);
    win->last_mouse_y = float(y);
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_MOUSE_MOVE;
    ev.mouse_x = float(x);
    ev.mouse_y = float(y);
    ev.mods = translate_mods(gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(ctrl)));
    win->queue.push(ev);
}

void on_motion_move(GtkEventControllerMotion* ctrl, double x, double y, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win) return;
    win->last_mouse_x = float(x);
    win->last_mouse_y = float(y);
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_MOUSE_MOVE;
    ev.mouse_x = float(x);
    ev.mouse_y = float(y);
    ev.mods = translate_mods(gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(ctrl)));
    win->queue.push(ev);
}

void on_motion_leave(GtkEventControllerMotion*, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win) return;
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_MOUSE_LEAVE;
    win->queue.push(ev);
}

void on_click_pressed(GtkGestureClick* g, int n_press, double x, double y, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win) return;
    win->last_mouse_x = float(x);
    win->last_mouse_y = float(y);
    const guint btn = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g));
    if (btn == GDK_BUTTON_PRIMARY && win->drawing_area) {
        gtk_widget_grab_focus(win->drawing_area);
    }
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_MOUSE_DOWN;
    ev.mouse_x = float(x);
    ev.mouse_y = float(y);
    ev.mouse_button = translate_mouse_button(btn);
    ev.click_count = uint32_t(std::max(1, n_press));
    ev.mods = translate_mods(gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g)));
    win->queue.push(ev);
}

void on_click_released(GtkGestureClick* g, int n_press, double x, double y, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win) return;
    win->last_mouse_x = float(x);
    win->last_mouse_y = float(y);
    const guint btn = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g));
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_MOUSE_UP;
    ev.mouse_x = float(x);
    ev.mouse_y = float(y);
    ev.mouse_button = translate_mouse_button(btn);
    ev.click_count = uint32_t(std::max(1, n_press));
    ev.mods = translate_mods(gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g)));
    win->queue.push(ev);
}

gboolean on_scroll(GtkEventControllerScroll* ctrl, double dx, double dy, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win) return FALSE;
    double scale_mult = 1.0;
#if GTK_CHECK_VERSION(4, 8, 0)
    if (gtk_event_controller_scroll_get_unit(ctrl) == GDK_SCROLL_UNIT_WHEEL) {
        scale_mult = 1.0;
    }
#endif
    int32_t ix = int32_t(std::lround(dx * scale_mult));
    int32_t iy = int32_t(std::lround(-dy * scale_mult));
    if (ix == 0 && dx != 0.0) ix = (dx > 0.0) ? 1 : -1;
    if (iy == 0 && dy != 0.0) iy = (dy < 0.0) ? 1 : -1;
    kova_win_event_c_t ev{};
    ev.kind = KOVA_WIN_EV_WHEEL;
    ev.mouse_x = win->last_mouse_x;
    ev.mouse_y = win->last_mouse_y;
    ev.delta_x = ix;
    ev.delta_y = iy;
    ev.mods = translate_mods(gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(ctrl)));
    win->queue.push(ev);
    return TRUE;
}

void on_im_commit(GtkIMContext*, const char* str, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win || !str || !*str) return;
    if (win->composing) {
        win->composing = false;
        push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, "", 0);
    }
    push_utf8_event(win, KOVA_WIN_EV_TEXT, std::string_view(str), 0);
}

void on_im_preedit_changed(GtkIMContext* ctx, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win || !ctx) return;
    char* str = nullptr;
    int cursor_chars = 0;
    gtk_im_context_get_preedit_string(ctx, &str, nullptr, &cursor_chars);
    if (str && *str) {
        win->composing = true;
        const size_t total_bytes = std::strlen(str);
        const glong char_count = g_utf8_strlen(str, gssize(total_bytes));
        const glong clamped = std::clamp<glong>(cursor_chars, 0, char_count);
        const char* cur_ptr = g_utf8_offset_to_pointer(str, clamped);
        const uint32_t byte_cursor = uint32_t(cur_ptr - str);
        push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, std::string_view(str, total_bytes), byte_cursor);
    } else if (win->composing) {
        win->composing = false;
        push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, "", 0);
    }
    g_free(str);
}

void on_im_preedit_end(GtkIMContext*, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win) return;
    if (win->composing) {
        win->composing = false;
        push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, "", 0);
    }
}

gboolean on_key_pressed(GtkEventControllerKey*, guint keyval, guint, GdkModifierType state,
                        gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win) return FALSE;
    const uint32_t mods = translate_mods(state);
    const uint32_t vkey = translate_keyval(keyval);
    const bool has_shortcut_mod = (mods & (KOVA_WIN_MOD_CTRL | KOVA_WIN_MOD_ALT | KOVA_WIN_MOD_SUPER)) != 0;
    const bool is_special = vkey >= 0x110000u;

    if (is_special || (has_shortcut_mod && vkey != 0)) {
        kova_win_event_c_t ev{};
        ev.kind = KOVA_WIN_EV_KEYDOWN;
        ev.key_code = vkey;
        ev.mods = mods;
        win->queue.push(ev);
        return TRUE;
    }

    // Fallback when IM context did not consume a printable key (e.g. simple/headless Xvfb keymap).
    if (!win->composing && !has_shortcut_mod) {
        const gunichar uc = gdk_keyval_to_unicode(keyval);
        if (uc >= 0x20u && uc != 0x7fu) {
            char utf8[8]{};
            const gint n = g_unichar_to_utf8(uc, utf8);
            if (n > 0) {
                push_utf8_event(win, KOVA_WIN_EV_TEXT, std::string_view(utf8, size_t(n)), 0);
                return TRUE;
            }
        }
    }
    return FALSE;
}

gboolean on_drop_files(GtkDropTarget*, const GValue* value, double x, double y, gpointer user_data) {
    auto* win = static_cast<kova_win_shell_t*>(user_data);
    if (!win || !value) return FALSE;
    bool accepted = false;
#if GTK_CHECK_VERSION(4, 6, 0)
    if (G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST)) {
        auto* list = static_cast<GdkFileList*>(g_value_get_boxed(value));
        if (list) {
            GSList* files = gdk_file_list_get_files(list);
            for (GSList* it = files; it != nullptr; it = it->next) {
                auto* gf = G_FILE(it->data);
                if (!gf) continue;
                gchar* path = g_file_get_path(gf);
                if (path && path[0] != '\0') {
                    win->dropped_files.emplace_back(path);
                    kova_win_event_c_t ev{};
                    ev.kind = KOVA_WIN_EV_DROP_FILES;
                    ev.mouse_x = float(x);
                    ev.mouse_y = float(y);
                    win->queue.push(ev);
                    accepted = true;
                }
                g_free(path);
            }
            g_slist_free(files);
        }
    }
#endif
    if (!accepted && G_VALUE_HOLDS(value, G_TYPE_FILE)) {
        auto* gf = G_FILE(g_value_get_object(value));
        if (gf) {
            gchar* path = g_file_get_path(gf);
            if (path && path[0] != '\0') {
                win->dropped_files.emplace_back(path);
                kova_win_event_c_t ev{};
                ev.kind = KOVA_WIN_EV_DROP_FILES;
                ev.mouse_x = float(x);
                ev.mouse_y = float(y);
                win->queue.push(ev);
                accepted = true;
            }
            g_free(path);
        }
    }
    return accepted ? TRUE : FALSE;
}

void on_settings_changed(GObject*, GParamSpec*, gpointer user_data) {
    push_theme_change_dedup(static_cast<kova_win_shell_t*>(user_data));
}

kova_win_shell_t* create_window_impl(kova_win_shell_t* owner,
                                     const uint8_t* title_utf8, size_t title_len,
                                     uint32_t width_px, uint32_t height_px,
                                     uint32_t flags) {
    if (width_px == 0 || height_px == 0 || width_px > 16384u || height_px > 16384u) return nullptr;
    if (!ensure_gtk_ready()) return nullptr;

    kova_win_shell_t* win = new (std::nothrow) kova_win_shell();
    if (!win) return nullptr;

    try {
        win->main_ctx = g_main_context_ref(g_main_context_default());

        float init_scale = 1.0f;
        if (owner && owner->window) {
            init_scale = widget_scale_factor(owner->window);
        } else if (GdkDisplay* disp = gdk_display_get_default()) {
            if (GListModel* mons = gdk_display_get_monitors(disp)) {
                if (g_list_model_get_n_items(mons) > 0) {
                    if (auto* mon = GDK_MONITOR(g_list_model_get_item(mons, 0))) {
                        const int sc = gdk_monitor_get_scale_factor(mon);
                        if (sc > 0) init_scale = float(sc);
                        g_object_unref(mon);
                    }
                }
            }
        }
        if (!(init_scale > 0.1f)) init_scale = 1.0f;

        const int log_w = int(std::max<long>(1L, std::lround(double(width_px) / init_scale)));
        const int log_h = int(std::max<long>(1L, std::lround(double(height_px) / init_scale)));

        win->host = std::make_unique<kova::ui_host::Gtk4NativeHost>(
            kova::ui::Viewport{float(log_w), float(log_h)});
        kova::ui_host::shell::layout(*win->host, float(log_w), float(log_h), true);

        GtkWidget* w = gtk_window_new();
        if (!w) {
            kova_win_destroy(win);
            return nullptr;
        }
        g_object_ref_sink(w);
        win->window = w;

        std::string title = (title_utf8 && title_len > 0)
            ? std::string(reinterpret_cast<const char*>(title_utf8), title_len)
            : std::string("Kova");
        gtk_window_set_title(GTK_WINDOW(w), title.c_str());
        gtk_window_set_default_size(GTK_WINDOW(w), log_w, log_h);

        if (owner && owner->window && (flags & KOVA_WIN_POPUP_OWNED)) {
            gtk_window_set_transient_for(GTK_WINDOW(w), GTK_WINDOW(owner->window));
            gtk_window_set_destroy_with_parent(GTK_WINDOW(w), FALSE);
        }
        if (flags & KOVA_WIN_POPUP_BORDERLESS) {
            gtk_window_set_decorated(GTK_WINDOW(w), FALSE);
        }
        if (flags & KOVA_WIN_POPUP_TOPMOST) {
            win->topmost = true;
        }

        win->drawing_area = gtk_drawing_area_new();
        gtk_widget_set_hexpand(win->drawing_area, TRUE);
        gtk_widget_set_vexpand(win->drawing_area, TRUE);
        gtk_widget_set_focusable(win->drawing_area, TRUE);
        gtk_widget_set_can_focus(win->drawing_area, TRUE);
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(win->drawing_area), on_draw, win, nullptr);
        gtk_window_set_child(GTK_WINDOW(w), win->drawing_area);

        g_signal_connect(w, "close-request", G_CALLBACK(on_close_request), win);
        g_signal_connect(w, "notify::is-active", G_CALLBACK(on_is_active_notify), win);
        g_signal_connect(win->drawing_area, "resize", G_CALLBACK(on_area_resize), win);

        // Motion controller
        GtkEventController* motion = gtk_event_controller_motion_new();
        g_signal_connect(motion, "enter", G_CALLBACK(on_motion_enter), win);
        g_signal_connect(motion, "motion", G_CALLBACK(on_motion_move), win);
        g_signal_connect(motion, "leave", G_CALLBACK(on_motion_leave), win);
        gtk_widget_add_controller(win->drawing_area, motion);

        // Mouse buttons controller (all buttons)
        GtkGesture* click = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
        g_signal_connect(click, "pressed", G_CALLBACK(on_click_pressed), win);
        g_signal_connect(click, "released", G_CALLBACK(on_click_released), win);
        gtk_widget_add_controller(win->drawing_area, GTK_EVENT_CONTROLLER(click));

        // Scroll controller
        GtkEventController* scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
        g_signal_connect(scroll, "scroll", G_CALLBACK(on_scroll), win);
        gtk_widget_add_controller(win->drawing_area, scroll);

        // IME + Keyboard controller
        win->im_ctx = gtk_im_multicontext_new();
        gtk_im_context_set_client_widget(win->im_ctx, win->drawing_area);
        gtk_im_context_set_use_preedit(win->im_ctx, TRUE);
        g_signal_connect(win->im_ctx, "commit", G_CALLBACK(on_im_commit), win);
        g_signal_connect(win->im_ctx, "preedit-changed", G_CALLBACK(on_im_preedit_changed), win);
        g_signal_connect(win->im_ctx, "preedit-end", G_CALLBACK(on_im_preedit_end), win);

        GtkEventController* key_ctrl = gtk_event_controller_key_new();
        gtk_event_controller_key_set_im_context(GTK_EVENT_CONTROLLER_KEY(key_ctrl), win->im_ctx);
        g_signal_connect(key_ctrl, "key-pressed", G_CALLBACK(on_key_pressed), win);
        gtk_widget_add_controller(win->drawing_area, key_ctrl);

        // File Drop target
#if GTK_CHECK_VERSION(4, 6, 0)
        GtkDropTarget* drop = gtk_drop_target_new(GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
#else
        GtkDropTarget* drop = gtk_drop_target_new(G_TYPE_FILE, GDK_ACTION_COPY);
#endif
        g_signal_connect(drop, "drop", G_CALLBACK(on_drop_files), win);
        gtk_widget_add_controller(win->drawing_area, GTK_EVENT_CONTROLLER(drop));

        // Theme / animation change notifications
        if (GtkSettings* settings = gtk_settings_get_default()) {
            win->settings_handlers[0] = g_signal_connect(
                settings, "notify::gtk-theme-name", G_CALLBACK(on_settings_changed), win);
            win->settings_handlers[1] = g_signal_connect(
                settings, "notify::gtk-application-prefer-dark-theme", G_CALLBACK(on_settings_changed), win);
            win->settings_handlers[2] = g_signal_connect(
                settings, "notify::gtk-enable-animations", G_CALLBACK(on_settings_changed), win);
        }

        win->width_px = width_px;
        win->height_px = height_px;
        win->scale = init_scale;

        if (flags & KOVA_WIN_POPUP_START_HIDDEN) {
            win->visible = false;
            gtk_widget_set_visible(w, FALSE);
        } else {
            win->visible = true;
            gtk_window_present(GTK_WINDOW(w));
            for (int i = 0; i < 40 && !gtk_widget_get_mapped(w); ++i) {
                if (!g_main_context_iteration(win->main_ctx, FALSE)) {
                    g_usleep(2000);
                }
            }
            for (int i = 0; i < 8; ++i) {
                if (!g_main_context_iteration(win->main_ctx, FALSE)) break;
            }
            gtk_widget_grab_focus(win->drawing_area);
            const int aw = gtk_widget_get_width(win->drawing_area);
            const int ah = gtk_widget_get_height(win->drawing_area);
            const float sc = widget_scale_factor(win->drawing_area);
            if (aw > 0 && ah > 0) {
                win->width_px = uint32_t(std::max<long>(1L, std::lround(double(aw) * sc)));
                win->height_px = uint32_t(std::max<long>(1L, std::lround(double(ah) * sc)));
                win->scale = sc;
            }
        }

        if (!win->resize_pending) {
            queue_resize(win);
        }
        return win;
    } catch (...) {
        kova_win_destroy(win);
        return nullptr;
    }
}

} // namespace

extern "C" {

bool kova_win_supported(void) {
    return ensure_gtk_ready();
}

bool kova_win_system_dark_mode(void) {
    const auto portal = query_portal_appearance();
    if (portal.color_scheme == kova::ui_host::Gtk4ColorScheme::Dark) return true;
    if (portal.color_scheme == kova::ui_host::Gtk4ColorScheme::Light) return false;
    if (!ensure_gtk_ready()) return false;
    if (GtkSettings* settings = gtk_settings_get_default()) {
        gboolean prefer_dark = FALSE;
        g_object_get(settings, "gtk-application-prefer-dark-theme", &prefer_dark, nullptr);
        if (prefer_dark) return true;
        gchar* theme_name = nullptr;
        g_object_get(settings, "gtk-theme-name", &theme_name, nullptr);
        bool is_dark = false;
        if (theme_name) {
            std::string lower(theme_name);
            for (char& c : lower) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            is_dark = (lower.find("dark") != std::string::npos);
            g_free(theme_name);
        }
        return is_dark;
    }
    return false;
}

bool kova_win_system_reduced_motion(void) {
    const auto portal = query_portal_appearance();
    if (portal.reduced_motion) return true;
    if (!ensure_gtk_ready()) return false;
    if (GtkSettings* settings = gtk_settings_get_default()) {
        gboolean enable_anim = TRUE;
        g_object_get(settings, "gtk-enable-animations", &enable_anim, nullptr);
        return !enable_anim;
    }
    return false;
}

uint32_t kova_win_system_accent_rgba(void) {
    const auto portal = query_portal_appearance();
    if (portal.accent_color) {
        auto ch = [](double x) -> uint32_t {
            return uint32_t(std::lround(std::clamp(x, 0.0, 1.0) * 255.0));
        };
        const auto& rgb = *portal.accent_color;
        return (ch(rgb[0]) << 24) | (ch(rgb[1]) << 16) | (ch(rgb[2]) << 8) | 0xffu;
    }
    return 0x3B82F6FFu;
}

uint32_t kova_win_refresh_rate_hz(kova_win_shell_t* win) {
    if (!win || !win->window) return 60u;
    GdkDisplay* disp = gtk_widget_get_display(win->window);
    if (!disp) return 60u;
    GdkMonitor* mon = nullptr;
    bool unref_mon = false;
    if (GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(win->window))) {
        mon = gdk_display_get_monitor_at_surface(disp, surf);
    }
    if (!mon) {
        if (GListModel* mons = gdk_display_get_monitors(disp)) {
            if (g_list_model_get_n_items(mons) > 0) {
                mon = GDK_MONITOR(g_list_model_get_item(mons, 0));
                unref_mon = (mon != nullptr);
            }
        }
    }
    uint32_t hz = 60u;
    if (mon) {
        const int mhz = gdk_monitor_get_refresh_rate(mon);
        if (mhz >= 30000) {
            hz = uint32_t((mhz + 500) / 1000);
        }
        if (unref_mon) g_object_unref(mon);
    }
    return hz;
}

bool kova_win_wait_vblank(kova_win_shell_t*) {
    return false;
}

bool kova_win_uses_kova_ui_host(void) {
    return true;
}

uint32_t kova_win_host_scene_node_count(const kova_win_shell_t* win) {
    if (!win || !win->host) return 0u;
    return uint32_t(win->host->node_count());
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
    gtk_window_unminimize(GTK_WINDOW(win->window));
    gtk_window_present(GTK_WINDOW(win->window));
    if (win->drawing_area) gtk_widget_grab_focus(win->drawing_area);
}

void kova_win_set_topmost(kova_win_shell_t* win, bool topmost) {
    if (!win) return;
    win->topmost = topmost;
}

void kova_win_set_visible(kova_win_shell_t* win, bool visible) {
    if (!win || !win->window) return;
    win->visible = visible;
    if (visible) {
        gtk_widget_set_visible(win->window, TRUE);
        gtk_window_present(GTK_WINDOW(win->window));
    } else {
        gtk_widget_set_visible(win->window, FALSE);
    }
}

bool kova_win_is_visible(const kova_win_shell_t* win) {
    return win && win->window && gtk_widget_get_visible(win->window) != FALSE;
}

void kova_win_set_pos(kova_win_shell_t* win, int32_t x_px, int32_t y_px) {
    if (!win) return;
    win->pos_x = x_px;
    win->pos_y = y_px;
}

bool kova_win_get_work_area(kova_win_shell_t* win, int32_t* out_x, int32_t* out_y,
                            int32_t* out_w, int32_t* out_h) {
    GdkDisplay* disp = (win && win->window)
        ? gtk_widget_get_display(win->window)
        : gdk_display_get_default();
    if (!disp) return false;
    GdkMonitor* mon = nullptr;
    bool unref_mon = false;
    if (win && win->window) {
        if (GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(win->window))) {
            mon = gdk_display_get_monitor_at_surface(disp, surf);
        }
    }
    if (!mon) {
        if (GListModel* mons = gdk_display_get_monitors(disp)) {
            if (g_list_model_get_n_items(mons) > 0) {
                mon = GDK_MONITOR(g_list_model_get_item(mons, 0));
                unref_mon = (mon != nullptr);
            }
        }
    }
    if (!mon) return false;
    GdkRectangle geom{};
    gdk_monitor_get_geometry(mon, &geom);
    const int sc = std::max(1, gdk_monitor_get_scale_factor(mon));
    if (unref_mon) g_object_unref(mon);
    if (out_x) *out_x = geom.x * sc;
    if (out_y) *out_y = geom.y * sc;
    if (out_w) *out_w = geom.width * sc;
    if (out_h) *out_h = geom.height * sc;
    return geom.width > 0 && geom.height > 0;
}

bool kova_win_has_events(const kova_win_shell_t* win) {
    return win && (!win->queue.empty() || win->resize_pending);
}

void kova_win_destroy(kova_win_shell_t* win) {
    if (!win) return;
    if (GtkSettings* settings = gtk_settings_get_default()) {
        for (gulong& h : win->settings_handlers) {
            if (h) {
                g_signal_handler_disconnect(settings, h);
                h = 0;
            }
        }
    }
    if (win->im_ctx) {
        g_signal_handlers_disconnect_by_data(win->im_ctx, win);
        gtk_im_context_set_client_widget(win->im_ctx, nullptr);
        g_clear_object(&win->im_ctx);
    }
    if (win->drawing_area) {
        g_signal_handlers_disconnect_by_data(win->drawing_area, win);
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(win->drawing_area), nullptr, nullptr, nullptr);
        win->drawing_area = nullptr;
    }
    if (win->window) {
        g_signal_handlers_disconnect_by_data(win->window, win);
        gtk_window_destroy(GTK_WINDOW(win->window));
        g_object_unref(win->window);
        win->window = nullptr;
    }
    if (win->main_ctx) {
        for (int i = 0; i < 8; ++i) {
            if (!g_main_context_iteration(win->main_ctx, FALSE)) break;
        }
        g_main_context_unref(win->main_ctx);
        win->main_ctx = nullptr;
    }
    if (win->fb_surface) {
        cairo_surface_destroy(win->fb_surface);
        win->fb_surface = nullptr;
    }
    win->host.reset();
    delete win;
}

bool kova_win_tray_create(kova_win_shell_t*, const uint8_t*, size_t, const uint8_t*, uint32_t, uint32_t) {
    return false;
}
bool kova_win_tray_set_tooltip(kova_win_shell_t*, const uint8_t*, size_t) { return false; }
bool kova_win_tray_set_icon_rgba(kova_win_shell_t*, const uint8_t*, uint32_t, uint32_t) { return false; }
bool kova_win_tray_get_anchor_rect(kova_win_shell_t*, int32_t*, int32_t*, int32_t*, int32_t*) { return false; }
void kova_win_tray_destroy(kova_win_shell_t*) {}

void kova_win_set_title(kova_win_shell_t* win, const uint8_t* title_utf8, size_t title_len) {
    if (!win || !win->window || (!title_utf8 && title_len)) return;
    std::string title(title_len ? reinterpret_cast<const char*>(title_utf8) : "", title_len);
    gtk_window_set_title(GTK_WINDOW(win->window), title.c_str());
}

void kova_win_set_appearance(kova_win_shell_t* win, bool dark_mode, uint32_t backdrop_kind) {
    if (!win) return;
    win->dark_mode = dark_mode;
    win->backdrop_kind = backdrop_kind;
    if (win->window) {
        if (dark_mode) {
            gtk_widget_add_css_class(win->window, "kova-dark");
            gtk_widget_remove_css_class(win->window, "kova-light");
        } else {
            gtk_widget_add_css_class(win->window, "kova-light");
            gtk_widget_remove_css_class(win->window, "kova-dark");
        }
    }
}

void kova_win_set_backdrop(kova_win_shell_t* win, uint32_t backdrop_kind) {
    if (!win) return;
    win->backdrop_kind = backdrop_kind;
}

void kova_win_sync_generic_chrome(kova_win_shell_t* win, float logical_w, float logical_h,
                                  bool is_dark, const uint8_t* title_utf8, size_t title_len) try {
    if (!win || (!title_utf8 && title_len) || title_len > INT_MAX ||
        !(logical_w > 0.0f && logical_h > 0.0f) ||
        !std::isfinite(logical_w) || !std::isfinite(logical_h)) {
        return;
    }
    if (win->host) {
        kova::ui::FrameArena arena(4096 + title_len);
        kova::ui_host::shell::generic_layout(arena, logical_w, logical_h, is_dark, title_utf8, title_len);
        win->host->apply(arena.seal());
    }
    kova_win_set_title(win, title_utf8, title_len);
    if (win->drawing_area) {
        std::string label(title_len ? reinterpret_cast<const char*>(title_utf8) : "", title_len);
        gtk_accessible_update_property(
            GTK_ACCESSIBLE(win->drawing_area),
            GTK_ACCESSIBLE_PROPERTY_LABEL,
            label.empty() ? nullptr : label.c_str(),
            -1);
    }
} catch (...) {}

size_t kova_win_poll_dropped_file(kova_win_shell_t* win, uint8_t* out_utf8, size_t cap) {
    if (!win || win->dropped_files.empty()) return 0;
    const std::string& front = win->dropped_files.front();
    const size_t n = front.size();
    if (!out_utf8 || cap < n) return n;
    if (n > 0) std::memcpy(out_utf8, front.data(), n);
    win->dropped_files.pop_front();
    return n;
}

bool kova_win_wake(kova_win_shell_t* win) {
    if (!win) return false;
    win->woken.store(true, std::memory_order_release);
    if (win->main_ctx) {
        g_main_context_wakeup(win->main_ctx);
    }
    return true;
}

bool kova_win_wait_events(kova_win_shell_t* win, uint32_t timeout_ms) {
    if (!win || !win->main_ctx) return false;
    GMainContext* ctx = win->main_ctx;

    bool any = false;
    while (g_main_context_iteration(ctx, FALSE)) {
        any = true;
    }
    if (win->woken.exchange(false, std::memory_order_acq_rel)) {
        any = true;
    }
    if (any || !win->queue.empty() || timeout_ms == 0) {
        return any || !win->queue.empty();
    }

    bool timed_out = false;
    GSource* timer = nullptr;
    if (timeout_ms != UINT32_MAX) {
        timer = g_timeout_source_new(timeout_ms);
        g_source_set_callback(
            timer,
            +[](gpointer data) -> gboolean {
                *static_cast<bool*>(data) = true;
                return G_SOURCE_REMOVE;
            },
            &timed_out, nullptr);
        g_source_attach(timer, ctx);
    }

    while (!timed_out) {
        if (win->woken.exchange(false, std::memory_order_acq_rel)) {
            any = true;
            break;
        }
        if (!win->queue.empty()) {
            any = true;
            break;
        }
        const gboolean dispatched = g_main_context_iteration(ctx, TRUE);
        if (dispatched && !timed_out) {
            any = true;
        }
        while (g_main_context_iteration(ctx, FALSE)) {
            if (!timed_out) any = true;
        }
        if (win->woken.exchange(false, std::memory_order_acq_rel)) {
            any = true;
            break;
        }
        if (any || !win->queue.empty()) break;
    }

    if (timer) {
        g_source_destroy(timer);
        g_source_unref(timer);
    }
    return any || !win->queue.empty();
}

bool kova_win_poll_event(kova_win_shell_t* win, kova_win_event_c_t* out_ev) {
    if (!win || !out_ev) return false;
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
    if (!win || !win->drawing_area || !fb_rgba ||
        fb_w_px == 0 || fb_h_px == 0 || rect_w_px == 0 || rect_h_px == 0 ||
        rect_w_px > 16384u || rect_h_px > 16384u ||
        uint64_t(src_x_px) + uint64_t(rect_w_px) > uint64_t(fb_w_px) ||
        uint64_t(src_y_px) + uint64_t(rect_h_px) > uint64_t(fb_h_px)) {
        return false;
    }

    bool full_copy = false;
    if (!win->fb_surface || win->fb_surf_w != rect_w_px || win->fb_surf_h != rect_h_px) {
        if (win->fb_surface) {
            cairo_surface_destroy(win->fb_surface);
            win->fb_surface = nullptr;
        }
        cairo_surface_t* surf = cairo_image_surface_create(
            CAIRO_FORMAT_ARGB32, int(rect_w_px), int(rect_h_px));
        if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
            if (surf) cairo_surface_destroy(surf);
            win->fb_surf_w = 0;
            win->fb_surf_h = 0;
            return false;
        }
        win->fb_surface = surf;
        win->fb_surf_w = rect_w_px;
        win->fb_surf_h = rect_h_px;
        full_copy = true;
    }
    if (win->fb_src_x != src_x_px || win->fb_src_y != src_y_px) {
        win->fb_src_x = src_x_px;
        win->fb_src_y = src_y_px;
        full_copy = true;
    }

    uint32_t local_y0 = (dirty_y0_px > src_y_px) ? std::min(dirty_y0_px - src_y_px, rect_h_px) : 0u;
    uint32_t local_y1 = (dirty_y1_px > src_y_px) ? std::min(dirty_y1_px - src_y_px, rect_h_px) : rect_h_px;
    if (full_copy || local_y1 <= local_y0) {
        local_y0 = 0u;
        local_y1 = rect_h_px;
    }

    cairo_surface_flush(win->fb_surface);
    uint8_t* dst = cairo_image_surface_get_data(win->fb_surface);
    const int dst_stride = cairo_image_surface_get_stride(win->fb_surface);
    if (!dst || dst_stride <= 0 || uint32_t(dst_stride) < rect_w_px * 4u) return false;

    const size_t src_stride = size_t(fb_w_px) * 4u;
    const uint8_t* src_base = fb_rgba + size_t(src_y_px + local_y0) * src_stride + size_t(src_x_px) * 4u;
    rgba_to_cairo_argb32_rows(
        src_base, src_stride,
        dst + size_t(local_y0) * size_t(dst_stride), size_t(dst_stride),
        rect_w_px, local_y1 - local_y0);
    cairo_surface_mark_dirty_rectangle(
        win->fb_surface, 0, int(local_y0), int(rect_w_px), int(local_y1 - local_y0));

    gtk_widget_queue_draw(win->drawing_area);
    if (win->main_ctx) {
        for (int i = 0; i < 4; ++i) {
            if (!g_main_context_iteration(win->main_ctx, FALSE)) break;
        }
    }
    ++win->present_count;
    return true;
}

void kova_win_set_ime_caret_rect(kova_win_shell_t* win, float x, float y, float w, float h) {
    if (!win || !win->im_ctx) return;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h)) return;
    const GdkRectangle rect{
        int(std::floor(x)),
        int(std::floor(y)),
        std::max(1, int(std::ceil(w))),
        std::max(1, int(std::ceil(h))),
    };
    gtk_im_context_set_cursor_location(win->im_ctx, &rect);
}

void kova_win_set_cursor(kova_win_shell_t* win, uint32_t kind) {
    if (!win || !win->drawing_area) return;
    const char* name = "default";
    switch (kind) {
    case KOVA_WIN_CURSOR_POINTER: name = "pointer"; break;
    case KOVA_WIN_CURSOR_TEXT: name = "text"; break;
    case KOVA_WIN_CURSOR_RESIZE_EW: name = "ew-resize"; break;
    case KOVA_WIN_CURSOR_RESIZE_NS: name = "ns-resize"; break;
    case KOVA_WIN_CURSOR_MOVE: name = "move"; break;
    case KOVA_WIN_CURSOR_NOT_ALLOWED: name = "not-allowed"; break;
    default: name = "default"; break;
    }
    GdkCursor* cur = gdk_cursor_new_from_name(name, nullptr);
    gtk_widget_set_cursor(win->drawing_area, cur);
    if (cur) g_object_unref(cur);
}

void kova_win_clipboard_copy(const uint8_t* utf8, size_t len) {
    if (!utf8 || len == 0) return;
    std::string str(reinterpret_cast<const char*>(utf8), len);
    {
        auto& cache = clipboard_cache();
        std::lock_guard<std::mutex> lk(cache.mu);
        cache.plain = str;
        cache.html.clear();
        cache.csv.clear();
        cache.has_plain = true;
        cache.has_rich = false;
    }
    if (GdkDisplay* disp = gdk_display_get_default()) {
        if (GdkClipboard* cb = gdk_display_get_clipboard(disp)) {
            gdk_clipboard_set_text(cb, str.c_str());
        }
    }
}

size_t kova_win_clipboard_paste(uint8_t* out_buf, size_t cap) {
    std::string text;
    bool got = false;
    if (GdkDisplay* disp = gdk_display_get_default()) {
        if (GdkClipboard* cb = gdk_display_get_clipboard(disp)) {
            if (!gdk_clipboard_is_local(cb)) {
                static constexpr const char* kTextMimes[] = {
                    "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", nullptr
                };
                got = read_remote_clipboard_bytes(cb, kTextMimes, text);
            }
        }
    }
    if (!got) {
        auto& cache = clipboard_cache();
        std::lock_guard<std::mutex> lk(cache.mu);
        if (cache.has_plain) {
            text = cache.plain;
            got = true;
        }
    }
    if (!got || text.empty()) return 0;
    if (!out_buf) return text.size();
    const size_t n = clamp_utf8_len(text.data(), text.size(), cap);
    if (n > 0) std::memcpy(out_buf, text.data(), n);
    return n;
}

int32_t kova_win_clipboard_set_rich(const char* plain, size_t plain_len,
                                    const char* html, size_t html_len,
                                    const char* csv, size_t csv_len) {
    if ((!plain && plain_len) || (!html && html_len) || (!csv && csv_len)) return 0;
    std::string p(plain ? plain : "", plain_len);
    std::string h(html ? html : "", html_len);
    std::string c(csv ? csv : "", csv_len);
    {
        auto& cache = clipboard_cache();
        std::lock_guard<std::mutex> lk(cache.mu);
        cache.plain = p;
        cache.html = h;
        cache.csv = c;
        cache.has_plain = true;
        cache.has_rich = true;
    }
    if (GdkDisplay* disp = gdk_display_get_default()) {
        if (GdkClipboard* cb = gdk_display_get_clipboard(disp)) {
            GBytes* bp = g_bytes_new(p.data(), p.size());
            GBytes* bh = g_bytes_new(h.data(), h.size());
            GBytes* bc = g_bytes_new(c.data(), c.size());
            GdkContentProvider* providers[3] = {
                gdk_content_provider_new_for_bytes("text/plain;charset=utf-8", bp),
                gdk_content_provider_new_for_bytes("text/html", bh),
                gdk_content_provider_new_for_bytes("text/csv", bc),
            };
            g_bytes_unref(bp);
            g_bytes_unref(bh);
            g_bytes_unref(bc);
            GdkContentProvider* uni = gdk_content_provider_new_union(providers, 3);
            gdk_clipboard_set_content(cb, uni);
            g_object_unref(uni);
        }
    }
    return 1;
}

int32_t kova_win_clipboard_get_format(int32_t kind, char* out, size_t cap, size_t* out_len) {
    if (!out_len) return 0;
    *out_len = 0;
    if (kind < 0 || kind > 2) return 0;

    std::string data;
    bool got = false;
    if (GdkDisplay* disp = gdk_display_get_default()) {
        if (GdkClipboard* cb = gdk_display_get_clipboard(disp)) {
            if (!gdk_clipboard_is_local(cb)) {
                static constexpr const char* kPlainMimes[] = {
                    "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", nullptr
                };
                static constexpr const char* kHtmlMimes[] = {"text/html", nullptr};
                static constexpr const char* kCsvMimes[] = {"text/csv", nullptr};
                const char* const* mimes = (kind == 0) ? kPlainMimes : (kind == 1 ? kHtmlMimes : kCsvMimes);
                got = read_remote_clipboard_bytes(cb, mimes, data);
            }
        }
    }
    if (!got) {
        auto& cache = clipboard_cache();
        std::lock_guard<std::mutex> lk(cache.mu);
        if (kind == 0 && cache.has_plain) {
            data = cache.plain;
            got = true;
        } else if (kind == 1 && cache.has_rich) {
            data = cache.html;
            got = true;
        } else if (kind == 2 && cache.has_rich) {
            data = cache.csv;
            got = true;
        }
    }
    if (!got) return 0;
    *out_len = data.size();
    if (out && cap < data.size()) return 0;
    if (out && !data.empty()) std::memcpy(out, data.data(), data.size());
    return 1;
}

bool kova_win_clipboard_set_files(const uint8_t* paths_nul_sep, size_t total_len, bool is_cut) {
    if (!paths_nul_sep || total_len == 0) return false;
    std::string canonical;
    std::string uri_list;
    std::string gnome_list = is_cut ? "cut" : "copy";

    size_t pos = 0;
    while (pos < total_len) {
        size_t end = pos;
        while (end < total_len && paths_nul_sep[end] != 0) ++end;
        if (end > pos) {
            std::string path(reinterpret_cast<const char*>(paths_nul_sep + pos), end - pos);
            canonical.append(path);
            canonical.push_back('\0');
            GFile* gf = g_file_new_for_path(path.c_str());
            if (gf) {
                gchar* uri = g_file_get_uri(gf);
                if (uri) {
                    uri_list.append(uri);
                    uri_list.append("\r\n");
                    gnome_list.push_back('\n');
                    gnome_list.append(uri);
                    g_free(uri);
                }
                g_object_unref(gf);
            }
        }
        pos = end + 1;
    }
    if (canonical.empty()) return false;

    {
        auto& cache = clipboard_cache();
        std::lock_guard<std::mutex> lk(cache.mu);
        cache.files_nul = canonical;
        cache.files_is_cut = is_cut;
        cache.has_files = true;
    }

    if (GdkDisplay* disp = gdk_display_get_default()) {
        if (GdkClipboard* cb = gdk_display_get_clipboard(disp)) {
            GBytes* bu = g_bytes_new(uri_list.data(), uri_list.size());
            GBytes* bg = g_bytes_new(gnome_list.data(), gnome_list.size());
            GdkContentProvider* providers[2] = {
                gdk_content_provider_new_for_bytes("x-special/gnome-copied-files", bg),
                gdk_content_provider_new_for_bytes("text/uri-list", bu),
            };
            g_bytes_unref(bu);
            g_bytes_unref(bg);
            GdkContentProvider* uni = gdk_content_provider_new_union(providers, 2);
            gdk_clipboard_set_content(cb, uni);
            g_object_unref(uni);
        }
    }
    return true;
}

size_t kova_win_clipboard_get_files(uint8_t* out_buf, size_t cap, bool* out_is_cut) {
    std::string files_nul;
    bool is_cut = false;
    bool got = false;
    if (GdkDisplay* disp = gdk_display_get_default()) {
        if (GdkClipboard* cb = gdk_display_get_clipboard(disp)) {
            if (!gdk_clipboard_is_local(cb)) {
                std::string raw;
                static constexpr const char* kGnomeMimes[] = {"x-special/gnome-copied-files", nullptr};
                static constexpr const char* kUriMimes[] = {"text/uri-list", nullptr};
                if (read_remote_clipboard_bytes(cb, kGnomeMimes, raw)) {
                    got = parse_uri_list_files(raw, files_nul, is_cut, true);
                } else if (read_remote_clipboard_bytes(cb, kUriMimes, raw)) {
                    got = parse_uri_list_files(raw, files_nul, is_cut, false);
                }
            }
        }
    }
    if (!got) {
        auto& cache = clipboard_cache();
        std::lock_guard<std::mutex> lk(cache.mu);
        if (cache.has_files && !cache.files_nul.empty()) {
            files_nul = cache.files_nul;
            is_cut = cache.files_is_cut;
            got = true;
        }
    }
    if (!got || files_nul.empty()) {
        if (out_is_cut) *out_is_cut = false;
        return 0;
    }
    if (out_is_cut) *out_is_cut = is_cut;
    if (!out_buf || cap < files_nul.size()) return files_nul.size();
    std::memcpy(out_buf, files_nul.data(), files_nul.size());
    return files_nul.size();
}

} // extern "C"
