#include "kova/ui_host/gtk4_host.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <list>
#include <utility>
#if defined(KOVA_HAVE_GTK4)
#include <gtk/gtk.h>
#endif
namespace kova::ui_host { namespace { constexpr std::string_view kAppearanceNs = "org.freedesktop.appearance"; template <class T> const T* portal_val(const Gtk4PortalSettings& s, std::string_view k) { const auto it = s.values.find(k); return it == s.values.end() ? nullptr : std::get_if<T>(&it->second); }
#if defined(KOVA_HAVE_GTK4)
constexpr auto kPortalService = "org.freedesktop.portal.Desktop"; constexpr auto kPortalPath = "/org/freedesktop/portal/desktop"; constexpr auto kSettingsIface = "org.freedesktop.portal.Settings"; constexpr auto kPendingChoosers = "kova-gtk4-pending-file-choosers"; template <class T> auto take_obj(T* o) { return std::unique_ptr<T, decltype(&g_object_unref)>(o, g_object_unref); }
auto take_var(GVariant* v) { return std::unique_ptr<GVariant, decltype(&g_variant_unref)>(v, g_variant_unref); } std::optional<Gtk4PortalValue> decode_setting(GVariant* v) { if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) return g_variant_get_uint32(v); if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) return g_variant_get_int32(v);
if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN)) return bool(g_variant_get_boolean(v)); if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE)) return g_variant_get_double(v); if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) return std::string(g_variant_get_string(v, nullptr)); if (g_variant_is_of_type(v, G_VARIANT_TYPE("(ddd)"))) {
std::array<double, 3> rgb{}; g_variant_get(v, "(ddd)", &rgb[0], &rgb[1], &rgb[2]); return rgb; } return std::nullopt; } void append_uri(Gtk4FileDialogResult& r, GFile* f) { if (!f) return; const auto owned = take_obj(f); std::unique_ptr<char, decltype(&g_free)> uri(g_file_get_uri(f), g_free); if (uri) r.uris.emplace_back(uri.get()); } void append_uris(Gtk4FileDialogResult& r, GListModel* files) {
if (!files) return; const auto owned = take_obj(files); const auto n = g_list_model_get_n_items(files); for (guint i = 0; i < n; ++i) append_uri(r, G_FILE(g_list_model_get_item(files, i))); } struct FileOp; using FileOps = std::list<std::shared_ptr<FileOp>>; struct FileOp { FileOp(Gtk4FileDialogMode m, Gtk4FileDialogCompletion c) : mode(m), complete(std::move(c)) {}
Gtk4FileDialogMode mode; Gtk4FileDialogCompletion complete; FileOps* pending = nullptr; FileOps::iterator pos;
#if GTK_CHECK_VERSION(4, 10, 0)
decltype(take_obj(g_cancellable_new())) cancellable = take_obj(g_cancellable_new()); void close_dialog() { g_cancellable_cancel(cancellable.get()); }
#else
GtkNativeDialog* dialog = nullptr; gulong handler = 0; ~FileOp() { close_dialog(); } void close_dialog() { if (!dialog) return; const auto owned = take_obj(std::exchange(dialog, nullptr)); g_signal_handler_disconnect(owned.get(), handler); gtk_native_dialog_destroy(owned.get()); }
#endif
}; void cancel_ops(FileOps& pending) { for (auto& op : pending) op->pending = nullptr; for (auto& op : pending) op->close_dialog(); for (auto& op : pending) { auto cb = std::move(op->complete); cb({.status = Gtk4PortalStatus::Cancelled}); } } std::shared_ptr<FileOp> track_op(GtkWidget* parent, Gtk4FileDialogMode m, Gtk4FileDialogCompletion cb) {
auto* pending = static_cast<FileOps*>(g_object_get_data(G_OBJECT(parent), kPendingChoosers)); if (!pending) { pending = new FileOps; g_object_set_data_full(G_OBJECT(parent), kPendingChoosers, pending, +[](gpointer d) { std::unique_ptr<FileOps> p(static_cast<FileOps*>(d)); cancel_ops(*p); }); } auto op = std::make_shared<FileOp>(m, std::move(cb)); op->pos = pending->insert(pending->end(), op);
op->pending = pending; return op; } void finish_op(FileOp& op, Gtk4FileDialogResult r) { auto* pending = std::exchange(op.pending, nullptr); if (!pending) return; const auto owned = std::move(*op.pos); pending->erase(op.pos);
#if !GTK_CHECK_VERSION(4, 10, 0)
op.close_dialog();
#endif
op.complete(std::move(r)); }
#if GTK_CHECK_VERSION(4, 10, 0)
void dialog_done(GObject* dlg, GAsyncResult* res, gpointer data) { std::unique_ptr<std::shared_ptr<FileOp>> cb(static_cast<std::shared_ptr<FileOp>*>(data)); auto& op = **cb; auto* chooser = GTK_FILE_DIALOG(dlg); Gtk4FileDialogResult out{.status = Gtk4PortalStatus::Success}; GError* err = nullptr; switch (op.mode) { case Gtk4FileDialogMode::Open: append_uri(out, gtk_file_dialog_open_finish(chooser, res, &err)); break;
case Gtk4FileDialogMode::OpenMultiple: append_uris(out, gtk_file_dialog_open_multiple_finish(chooser, res, &err)); break; case Gtk4FileDialogMode::Save: append_uri(out, gtk_file_dialog_save_finish(chooser, res, &err)); break; case Gtk4FileDialogMode::SelectFolder: append_uri(out, gtk_file_dialog_select_folder_finish(chooser, res, &err)); break; }
std::unique_ptr<GError, decltype(&g_error_free)> owned_err(err, g_error_free); if (err && (g_error_matches(err, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) || g_error_matches(err, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_CANCELLED) || g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))) { out.status = Gtk4PortalStatus::Cancelled; } else if (err || out.uris.empty()) {
out.status = Gtk4PortalStatus::Error; out.error = err ? err->message : "GTK file chooser returned no files"; } finish_op(op, std::move(out)); }
#else
void legacy_done(GtkNativeDialog* dlg, int resp, gpointer data) { Gtk4FileDialogResult out{.status = Gtk4PortalStatus::Cancelled}; if (resp == GTK_RESPONSE_ACCEPT) { append_uris(out, gtk_file_chooser_get_files(GTK_FILE_CHOOSER(dlg))); out.status = out.uris.empty() ? Gtk4PortalStatus::Error : Gtk4PortalStatus::Success; if (out.uris.empty()) out.error = "GTK file chooser returned no files"; }
finish_op(*static_cast<FileOp*>(data), std::move(out)); }
#endif
class NativePortalBackend final : public Gtk4PortalBackend { public: explicit NativePortalBackend(GDBusConnection* conn) : conn_(take_obj(conn ? G_DBUS_CONNECTION(g_object_ref(conn)) : nullptr)) {} void choose_file(Gtk4FileDialogRequest req, GtkWidget* parent, Gtk4FileDialogCompletion cb) override { if (!parent) { cb({}); return; }
#if GTK_CHECK_VERSION(4, 10, 0)
const auto chooser = take_obj(gtk_file_dialog_new()); auto* win = GTK_WINDOW(parent); gtk_file_dialog_set_modal(chooser.get(), TRUE); if (!req.title.empty()) gtk_file_dialog_set_title(chooser.get(), req.title.c_str()); if (!req.initial_folder_uri.empty()) { const auto dir = take_obj(g_file_new_for_uri(req.initial_folder_uri.c_str())); gtk_file_dialog_set_initial_folder(chooser.get(), dir.get()); }
if (req.mode == Gtk4FileDialogMode::Save && !req.suggested_name.empty()) gtk_file_dialog_set_initial_name(chooser.get(), req.suggested_name.c_str()); auto op = track_op(parent, req.mode, std::move(cb)); auto* canc = op->cancellable.get(); auto hold = std::make_unique<std::shared_ptr<FileOp>>(op); switch (req.mode) {
case Gtk4FileDialogMode::Open: gtk_file_dialog_open(chooser.get(), win, canc, dialog_done, hold.release()); return; case Gtk4FileDialogMode::OpenMultiple: gtk_file_dialog_open_multiple(chooser.get(), win, canc, dialog_done, hold.release()); return; case Gtk4FileDialogMode::Save: gtk_file_dialog_save(chooser.get(), win, canc, dialog_done, hold.release()); return;
case Gtk4FileDialogMode::SelectFolder: gtk_file_dialog_select_folder(chooser.get(), win, canc, dialog_done, hold.release()); return; } finish_op(*op, {.status = Gtk4PortalStatus::Error, .error = "invalid GTK file chooser mode"});
#else
GtkFileChooserAction act = GTK_FILE_CHOOSER_ACTION_OPEN; if (req.mode == Gtk4FileDialogMode::Save) act = GTK_FILE_CHOOSER_ACTION_SAVE; else if (req.mode == Gtk4FileDialogMode::SelectFolder) act = GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER; auto chooser = take_obj(gtk_file_chooser_native_new(req.title.empty() ? nullptr : req.title.c_str(), GTK_WINDOW(parent), act, nullptr, nullptr));
auto* dlg = GTK_NATIVE_DIALOG(chooser.get()); gtk_native_dialog_set_modal(dlg, TRUE); gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(chooser.get()), req.mode == Gtk4FileDialogMode::OpenMultiple); if (!req.initial_folder_uri.empty()) { const auto dir = take_obj(g_file_new_for_uri(req.initial_folder_uri.c_str())); gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(chooser.get()), dir.get(), nullptr); }
if (req.mode == Gtk4FileDialogMode::Save && !req.suggested_name.empty()) gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(chooser.get()), req.suggested_name.c_str()); auto op = track_op(parent, req.mode, std::move(cb)); op->handler = g_signal_connect(dlg, "response", G_CALLBACK(legacy_done), op.get()); op->dialog = GTK_NATIVE_DIALOG(chooser.release()); gtk_native_dialog_show(dlg);
#endif
} Gtk4PortalSettings read_settings(std::string_view ns_view) override { const std::string ns(ns_view); if (ns.empty() || ns.find('\0') != std::string::npos || !g_utf8_validate(ns.c_str(), -1, nullptr)) return {.status = Gtk4PortalStatus::Error, .error = "invalid XDG settings namespace"}; GError* err = nullptr;
auto bus = take_obj(conn_ ? G_DBUS_CONNECTION(g_object_ref(conn_.get())) : g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err)); if (!bus) { std::unique_ptr<GError, decltype(&g_error_free)> oe(err, g_error_free); return {.status = Gtk4PortalStatus::Unavailable, .error = err ? err->message : "D-Bus session bus unavailable"}; } const auto* dest = g_dbus_connection_get_unique_name(bus.get()) ? kPortalService : nullptr;
const char* nss[] = {ns.c_str(), nullptr}; const auto reply = take_var(g_dbus_connection_call_sync( bus.get(), dest, kPortalPath, kSettingsIface, "ReadAll", g_variant_new("(^as)", nss), G_VARIANT_TYPE("(a{sa{sv}})"), G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &err)); std::unique_ptr<GError, decltype(&g_error_free)> oe(err, g_error_free); if (!reply) {
const bool unavail = g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) || g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER) || g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CLOSED); return {.status = unavail ? Gtk4PortalStatus::Unavailable : Gtk4PortalStatus::Error, .error = err ? err->message : "XDG Settings portal did not reply"}; }
Gtk4PortalSettings out{.status = Gtk4PortalStatus::Success}; const auto by_ns = take_var(g_variant_get_child_value(reply.get(), 0)); const auto vals = take_var(g_variant_lookup_value(by_ns.get(), ns.c_str(), G_VARIANT_TYPE_VARDICT)); if (!vals) return out; GVariantIter it; g_variant_iter_init(&it, vals.get()); const char* key = nullptr; GVariant* val = nullptr; while (g_variant_iter_next(&it, "{&sv}", &key, &val)) {
const auto ov = take_var(val); if (auto dec = decode_setting(val)) out.values.insert_or_assign(key, std::move(*dec)); } return out; } private: std::unique_ptr<GDBusConnection, decltype(&g_object_unref)> conn_; };
#endif
} // namespace
#if defined(KOVA_HAVE_GTK4)
namespace detail { void cancel_native_file_choosers(GtkWidget* parent) { std::unique_ptr<FileOps> p(static_cast<FileOps*>(g_object_steal_data(G_OBJECT(parent), kPendingChoosers))); if (p) cancel_ops(*p); }
} // namespace detail
std::shared_ptr<Gtk4PortalBackend> make_gtk4_portal_backend(GDBusConnection* conn) { return std::make_shared<NativePortalBackend>(conn); }
#endif
Gtk4Appearance Gtk4NativeHost::portal_appearance() const { const auto s = read_portal_settings(kAppearanceNs); Gtk4Appearance out; if (s.status != Gtk4PortalStatus::Success) { return out; } if (const auto* sc = portal_val<uint32_t>(s, "color-scheme")) { if (*sc == 1) out.color_scheme = Gtk4ColorScheme::Dark; else if (*sc == 2) out.color_scheme = Gtk4ColorScheme::Light; }
if (const auto* rgb = portal_val<std::array<double, 3>>(s, "accent-color"); rgb && std::ranges::all_of(*rgb, [](double c) { return c >= 0 && c <= 1; })) out.accent_color = *rgb; if (const auto* ct = portal_val<uint32_t>(s, "contrast")) out.high_contrast = *ct == 1; if (const auto* rm = portal_val<uint32_t>(s, "reduced-motion")) { out.reduced_motion = *rm == 1; } return out; }
} // namespace kova::ui_host

namespace {
[[maybe_unused]] constexpr uint32_t kKovaDialogOpenFile = 0, kKovaDialogOpenMultiple = 1, kKovaDialogOpenDirectory = 2, kKovaDialogSaveFile = 3;
[[maybe_unused]] constexpr int32_t kKovaDialogAccepted = 0, kKovaDialogCancelled = 1, kKovaDialogUnavailable = 2, kKovaDialogError = -1, kKovaDialogBufferTooSmall = -2;

int32_t gtk4_write_dialog_payload(std::string_view payload, char* out_buf, size_t out_cap, size_t* out_len, int32_t ok_status) noexcept {
    if (payload.empty()) {
        if (out_len) *out_len = 0;
        if (out_buf && out_cap > 0) out_buf[0] = '\0';
        return ok_status;
    }
    if (ok_status == kKovaDialogError) {
        if (!out_buf || out_cap == 0) { if (out_len) *out_len = 0; return kKovaDialogError; }
        const size_t n = payload.size() <= out_cap ? payload.size() : (out_cap > 1 ? out_cap - 1 : out_cap);
        std::memcpy(out_buf, payload.data(), n);
        if (n < out_cap) out_buf[n] = '\0';
        if (out_len) *out_len = n;
        return kKovaDialogError;
    }
    if (out_len) *out_len = payload.size();
    if (!out_buf || payload.size() > out_cap) return kKovaDialogBufferTooSmall;
    std::memcpy(out_buf, payload.data(), payload.size());
    if (payload.size() < out_cap) out_buf[payload.size()] = '\0';
    return ok_status;
}

bool gtk4_is_headless_env() noexcept {
    const char* h = std::getenv("KOVA_HEADLESS");
    if (h && h[0] == '1' && h[1] == '\0') return true;
    const char* d = std::getenv("DISPLAY"), *w = std::getenv("WAYLAND_DISPLAY");
    return !(d && d[0] != '\0') && !(w && w[0] != '\0');
}

#if defined(KOVA_HAVE_GTK4)
template <class T> auto take_gobj(T* o) { return std::unique_ptr<T, decltype(&g_object_unref)>(o, g_object_unref); }

struct GtkFilterSpec { std::string name; std::vector<std::string> exts; bool allow_all = false; };

std::vector<GtkFilterSpec> parse_gtk_filters(const char* spec_utf8) {
    std::vector<GtkFilterSpec> out;
    if (!spec_utf8 || spec_utf8[0] == '\0') return out;
    std::string_view view(spec_utf8);
    for (size_t ls = 0; ls <= view.size();) {
        size_t le = view.find('\n', ls);
        if (le == std::string_view::npos) le = view.size();
        std::string_view line = view.substr(ls, le - ls);
        if (!line.empty()) {
            size_t tab = line.find('\t');
            GtkFilterSpec f;
            f.name = std::string(tab == std::string_view::npos ? line : line.substr(0, tab));
            if (tab == std::string_view::npos) {
                f.allow_all = true;
            } else {
                for (size_t p = tab + 1; p <= line.size();) {
                    size_t nx = line.find('\t', p);
                    if (nx == std::string_view::npos) nx = line.size();
                    std::string_view raw = line.substr(p, nx - p);
                    if (raw == "*" || raw == "*.*" || raw == ".*") {
                        f.allow_all = true;
                    } else {
                        if (raw.size() >= 2 && raw[0] == '*' && raw[1] == '.') raw.remove_prefix(2);
                        while (!raw.empty() && raw.front() == '.') raw.remove_prefix(1);
                        if (!raw.empty() && raw.find_first_of(";*?:") == std::string_view::npos) f.exts.emplace_back(raw);
                    }
                    if (nx == line.size()) break;
                    p = nx + 1;
                }
                if (f.exts.empty()) f.allow_all = true;
            }
            if (!f.name.empty()) out.push_back(std::move(f));
        }
        if (le == view.size()) break;
        ls = le + 1;
    }
    return out;
}

GtkWindow* find_mapped_parent() noexcept {
    GtkWindow* parent = nullptr;
    if (GList* tops = gtk_window_list_toplevels()) {
        for (GList* it = tops; it != nullptr; it = it->next) {
            auto* w = GTK_WINDOW(it->data);
            if (w && gtk_widget_get_mapped(GTK_WIDGET(w))) {
                parent = w;
                if (gtk_window_is_active(w)) break;
            }
        }
        g_list_free(tops);
    }
    return parent;
}

struct GtkDialogSyncState {
    uint32_t mode = kKovaDialogOpenFile;
    GMainLoop* loop = nullptr;
    int32_t status = kKovaDialogCancelled;
    std::string payload;
    bool finished = false;

    bool append_local_file(GFile* f) {
        if (!f) return false;
        auto owned = take_gobj(f);
        std::unique_ptr<char, decltype(&g_free)> p(g_file_get_path(f), g_free);
        if (!p || p.get()[0] == '\0' || !g_utf8_validate(p.get(), -1, nullptr)) return false;
        if (!payload.empty()) payload.push_back('\0');
        payload.append(p.get());
        return true;
    }

    void finish(int32_t st, std::string msg = {}) {
        status = st;
        if (!msg.empty()) payload = std::move(msg);
        finished = true;
        if (loop && g_main_loop_is_running(loop)) g_main_loop_quit(loop);
    }
};

#if GTK_CHECK_VERSION(4, 10, 0)
void c_dialog_done(GObject* dlg, GAsyncResult* res, gpointer data) {
    auto* st = static_cast<GtkDialogSyncState*>(data);
    auto* chooser = GTK_FILE_DIALOG(dlg);
    GError* err = nullptr;
    bool ok = true;
    if (st->mode == kKovaDialogOpenMultiple) {
        if (GListModel* files = gtk_file_dialog_open_multiple_finish(chooser, res, &err)) {
            auto owned = take_gobj(files);
            const guint n = g_list_model_get_n_items(files);
            for (guint i = 0; i < n; ++i) {
                if (!st->append_local_file(G_FILE(g_list_model_get_item(files, i)))) { ok = false; break; }
            }
        }
    } else {
        GFile* f = nullptr;
        if (st->mode == kKovaDialogSaveFile) f = gtk_file_dialog_save_finish(chooser, res, &err);
        else if (st->mode == kKovaDialogOpenDirectory) f = gtk_file_dialog_select_folder_finish(chooser, res, &err);
        else f = gtk_file_dialog_open_finish(chooser, res, &err);
        if (f && !st->append_local_file(f)) ok = false;
    }
    std::unique_ptr<GError, decltype(&g_error_free)> oe(err, g_error_free);
    if (err && (g_error_matches(err, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) ||
                g_error_matches(err, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_CANCELLED) ||
                g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))) {
        st->finish(kKovaDialogCancelled);
    } else if (err) {
        st->finish(kKovaDialogError, err->message ? err->message : "GTK4 file dialog failed");
    } else if (!ok) {
        st->finish(kKovaDialogError, "GTK4 file dialog returned non-local or invalid UTF-8 path");
    } else if (st->payload.empty()) {
        st->finish(kKovaDialogError, "GTK4 file dialog returned no paths");
    } else {
        st->finish(kKovaDialogAccepted);
    }
}
#else
void c_legacy_done(GtkNativeDialog* dlg, int resp, gpointer data) {
    auto* st = static_cast<GtkDialogSyncState*>(data);
    if (resp != GTK_RESPONSE_ACCEPT) { st->finish(kKovaDialogCancelled); return; }
    bool ok = true;
    if (GListModel* files = gtk_file_chooser_get_files(GTK_FILE_CHOOSER(dlg))) {
        auto owned = take_gobj(files);
        const guint n = g_list_model_get_n_items(files);
        for (guint i = 0; i < n; ++i) {
            if (!st->append_local_file(G_FILE(g_list_model_get_item(files, i)))) { ok = false; break; }
        }
    }
    if (!ok) st->finish(kKovaDialogError, "GTK4 file dialog returned non-local or invalid UTF-8 path");
    else if (st->payload.empty()) st->finish(kKovaDialogError, "GTK4 file dialog returned no paths");
    else st->finish(kKovaDialogAccepted);
}
#endif
#endif
} // namespace

extern "C" int32_t kova_gtk4_show_file_dialog(
    uint32_t mode, const char* title_utf8, const char* default_dir_utf8, const char* default_name_utf8,
    const char* filters_spec_utf8, uint32_t flags, char* out_buf, size_t out_cap, size_t* out_len) noexcept {
    if (out_len) *out_len = 0;
    if (mode > kKovaDialogSaveFile) return gtk4_write_dialog_payload("invalid file dialog mode", out_buf, out_cap, out_len, kKovaDialogError);
    if (gtk4_is_headless_env()) return kKovaDialogUnavailable;
#if !defined(KOVA_HAVE_GTK4)
    (void)title_utf8; (void)default_dir_utf8; (void)default_name_utf8; (void)filters_spec_utf8; (void)flags;
    return kKovaDialogUnavailable;
#else
    (void)flags;
    try {
        if (!gtk_init_check() || gdk_display_get_default() == nullptr) return kKovaDialogUnavailable;
        GMainContext* ctx = g_main_context_default();
        if (!g_main_context_acquire(ctx)) {
            return gtk4_write_dialog_payload("GTK4 main context owned by another thread", out_buf, out_cap, out_len, kKovaDialogError);
        }
        struct CtxRelease { GMainContext* c; ~CtxRelease() { g_main_context_release(c); } } ctx_guard{ctx};

        std::unique_ptr<GMainLoop, decltype(&g_main_loop_unref)> loop(g_main_loop_new(ctx, FALSE), g_main_loop_unref);
        GtkDialogSyncState st{mode, loop.get()};
        GtkWindow* parent = find_mapped_parent();
        const auto filters = (mode != kKovaDialogOpenDirectory) ? parse_gtk_filters(filters_spec_utf8) : std::vector<GtkFilterSpec>{};
        auto init_dir = (default_dir_utf8 && default_dir_utf8[0] != '\0')
            ? take_gobj(std::string_view(default_dir_utf8).rfind("file://", 0) == 0
                            ? g_file_new_for_uri(default_dir_utf8)
                            : g_file_new_for_path(default_dir_utf8))
            : take_gobj(static_cast<GFile*>(nullptr));

#if GTK_CHECK_VERSION(4, 10, 0)
        auto chooser = take_gobj(gtk_file_dialog_new());
        gtk_file_dialog_set_modal(chooser.get(), parent != nullptr ? TRUE : FALSE);
        if (title_utf8 && title_utf8[0] != '\0') gtk_file_dialog_set_title(chooser.get(), title_utf8);
        if (init_dir) gtk_file_dialog_set_initial_folder(chooser.get(), init_dir.get());
        if (mode == kKovaDialogSaveFile && default_name_utf8 && default_name_utf8[0] != '\0') {
            gtk_file_dialog_set_initial_name(chooser.get(), default_name_utf8);
        }
        if (!filters.empty()) {
            auto store = take_gobj(g_list_store_new(GTK_TYPE_FILE_FILTER));
            GtkFileFilter* first_ff = nullptr;
            for (const auto& f : filters) {
                auto ff = take_gobj(GTK_FILE_FILTER(g_object_ref_sink(gtk_file_filter_new())));
                gtk_file_filter_set_name(ff.get(), f.name.c_str());
                if (f.allow_all || f.exts.empty()) {
                    gtk_file_filter_add_pattern(ff.get(), "*");
                } else {
                    for (const auto& ext : f.exts) gtk_file_filter_add_pattern(ff.get(), ("*." + ext).c_str());
                }
                if (!first_ff) first_ff = ff.get();
                g_list_store_append(store.get(), ff.get());
            }
            gtk_file_dialog_set_filters(chooser.get(), G_LIST_MODEL(store.get()));
            if (first_ff) gtk_file_dialog_set_default_filter(chooser.get(), first_ff);
        }
        if (mode == kKovaDialogOpenMultiple) gtk_file_dialog_open_multiple(chooser.get(), parent, nullptr, c_dialog_done, &st);
        else if (mode == kKovaDialogSaveFile) gtk_file_dialog_save(chooser.get(), parent, nullptr, c_dialog_done, &st);
        else if (mode == kKovaDialogOpenDirectory) gtk_file_dialog_select_folder(chooser.get(), parent, nullptr, c_dialog_done, &st);
        else gtk_file_dialog_open(chooser.get(), parent, nullptr, c_dialog_done, &st);
        if (!st.finished) g_main_loop_run(loop.get());
#else
        GtkFileChooserAction act = mode == kKovaDialogSaveFile ? GTK_FILE_CHOOSER_ACTION_SAVE
            : (mode == kKovaDialogOpenDirectory ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN);
        auto chooser = take_gobj(gtk_file_chooser_native_new(title_utf8 && title_utf8[0] != '\0' ? title_utf8 : nullptr, parent, act, nullptr, nullptr));
        auto* dlg = GTK_NATIVE_DIALOG(chooser.get());
        gtk_native_dialog_set_modal(dlg, parent != nullptr ? TRUE : FALSE);
        gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(chooser.get()), mode == kKovaDialogOpenMultiple);
        if (init_dir) gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(chooser.get()), init_dir.get(), nullptr);
        if (mode == kKovaDialogSaveFile && default_name_utf8 && default_name_utf8[0] != '\0') {
            gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(chooser.get()), default_name_utf8);
        }
        for (const auto& f : filters) {
            GtkFileFilter* ff = gtk_file_filter_new();
            gtk_file_filter_set_name(ff, f.name.c_str());
            if (f.allow_all || f.exts.empty()) gtk_file_filter_add_pattern(ff, "*");
            else for (const auto& ext : f.exts) gtk_file_filter_add_pattern(ff, ("*." + ext).c_str());
            gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(chooser.get()), ff);
        }
        const gulong sig = g_signal_connect(dlg, "response", G_CALLBACK(c_legacy_done), &st);
        gtk_native_dialog_show(dlg);
        if (!st.finished) g_main_loop_run(loop.get());
        g_signal_handler_disconnect(dlg, sig);
        gtk_native_dialog_destroy(dlg);
#endif
        if (st.status == kKovaDialogCancelled || st.status == kKovaDialogUnavailable) return st.status;
        return gtk4_write_dialog_payload(st.payload, out_buf, out_cap, out_len, st.status);
    } catch (...) {
        return gtk4_write_dialog_payload("unhandled exception in GTK4 file dialog", out_buf, out_cap, out_len, kKovaDialogError);
    }
#endif
}
