#include "kova/ui_host/gtk4_host.hpp"
#include <algorithm>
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

#include <cstdlib>
#include <cstring>

namespace {

constexpr uint32_t kKovaDialogOpenFile = 0;
constexpr uint32_t kKovaDialogOpenMultiple = 1;
constexpr uint32_t kKovaDialogOpenDirectory = 2;
constexpr uint32_t kKovaDialogSaveFile = 3;

constexpr int32_t kKovaDialogAccepted = 0;
constexpr int32_t kKovaDialogCancelled = 1;
constexpr int32_t kKovaDialogUnavailable = 2;
constexpr int32_t kKovaDialogError = -1;
constexpr int32_t kKovaDialogBufferTooSmall = -2;

int32_t gtk4_write_dialog_payload(
    std::string_view payload,
    char* out_buf,
    size_t out_cap,
    size_t* out_len,
    int32_t ok_status) noexcept {
    if (out_len != nullptr) {
        *out_len = payload.size();
    }
    if (payload.empty()) {
        if (out_buf != nullptr && out_cap > 0) {
            out_buf[0] = '\0';
        }
        return ok_status;
    }
    if (out_buf == nullptr || payload.size() > out_cap) {
        return ok_status == kKovaDialogError ? kKovaDialogError : kKovaDialogBufferTooSmall;
    }
    std::memcpy(out_buf, payload.data(), payload.size());
    if (payload.size() < out_cap) {
        out_buf[payload.size()] = '\0';
    }
    return ok_status;
}

bool gtk4_is_headless_env() noexcept {
    const char* headless = std::getenv("KOVA_HEADLESS");
    if (headless != nullptr && headless[0] == '1' && headless[1] == '\0') {
        return true;
    }
    const char* display = std::getenv("DISPLAY");
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    const bool has_x11 = display != nullptr && display[0] != '\0';
    const bool has_wayland = wayland != nullptr && wayland[0] != '\0';
    return !has_x11 && !has_wayland;
}

} // namespace

extern "C" int32_t kova_gtk4_show_file_dialog(
    uint32_t mode,
    const char* title_utf8,
    const char* default_dir_utf8,
    const char* default_name_utf8,
    const char* filters_spec_utf8,
    uint32_t flags,
    char* out_buf,
    size_t out_cap,
    size_t* out_len) noexcept {
    if (out_len != nullptr) {
        *out_len = 0;
    }
    if (mode > kKovaDialogSaveFile) {
        return gtk4_write_dialog_payload("invalid file dialog mode", out_buf, out_cap, out_len, kKovaDialogError);
    }
    if (gtk4_is_headless_env()) {
        return kKovaDialogUnavailable;
    }
#if !defined(KOVA_HAVE_GTK4)
    (void)title_utf8;
    (void)default_dir_utf8;
    (void)default_name_utf8;
    (void)filters_spec_utf8;
    (void)flags;
    return kKovaDialogUnavailable;
#else
    (void)filters_spec_utf8;
    (void)flags;
    try {
        if (!gtk_init_check()) {
            return kKovaDialogUnavailable;
        }
        kova::ui_host::Gtk4FileDialogRequest req;
        switch (mode) {
            case kKovaDialogOpenFile: req.mode = kova::ui_host::Gtk4FileDialogMode::Open; break;
            case kKovaDialogOpenMultiple: req.mode = kova::ui_host::Gtk4FileDialogMode::OpenMultiple; break;
            case kKovaDialogOpenDirectory: req.mode = kova::ui_host::Gtk4FileDialogMode::SelectFolder; break;
            case kKovaDialogSaveFile: req.mode = kova::ui_host::Gtk4FileDialogMode::Save; break;
            default:
                return gtk4_write_dialog_payload("invalid file dialog mode", out_buf, out_cap, out_len, kKovaDialogError);
        }
        if (title_utf8 != nullptr && title_utf8[0] != '\0') {
            req.title = title_utf8;
        }
        if (default_dir_utf8 != nullptr && default_dir_utf8[0] != '\0') {
            std::string_view dir_sv(default_dir_utf8);
            if (dir_sv.find("://") != std::string_view::npos) {
                req.initial_folder_uri = std::string(dir_sv);
            } else {
                std::unique_ptr<char, decltype(&g_free)> uri(
                    g_filename_to_uri(default_dir_utf8, nullptr, nullptr), g_free);
                if (uri) {
                    req.initial_folder_uri = uri.get();
                }
            }
        }
        if (default_name_utf8 != nullptr && default_name_utf8[0] != '\0') {
            req.suggested_name = default_name_utf8;
        }

        auto backend = kova::ui_host::make_gtk4_portal_backend(nullptr);
        GtkWidget* parent = gtk_window_new();
        if (parent == nullptr) {
            return kKovaDialogUnavailable;
        }
        GMainLoop* loop = g_main_loop_new(nullptr, FALSE);
        kova::ui_host::Gtk4FileDialogResult portal_res{};
        bool finished = false;
        backend->choose_file(std::move(req), parent, [&](kova::ui_host::Gtk4FileDialogResult r) {
            portal_res = std::move(r);
            finished = true;
            if (g_main_loop_is_running(loop)) {
                g_main_loop_quit(loop);
            }
        });
        if (!finished) {
            g_main_loop_run(loop);
        }
        g_main_loop_unref(loop);
        gtk_window_destroy(GTK_WINDOW(parent));

        if (portal_res.status == kova::ui_host::Gtk4PortalStatus::Cancelled) {
            return kKovaDialogCancelled;
        }
        if (portal_res.status == kova::ui_host::Gtk4PortalStatus::Unavailable) {
            return kKovaDialogUnavailable;
        }
        if (portal_res.status != kova::ui_host::Gtk4PortalStatus::Success) {
            const std::string err = portal_res.error.empty() ? "GTK4 file dialog failed" : portal_res.error;
            return gtk4_write_dialog_payload(err, out_buf, out_cap, out_len, kKovaDialogError);
        }
        std::string payload;
        bool first = true;
        for (const auto& uri : portal_res.uris) {
            std::string path = uri;
            if (uri.rfind("file://", 0) == 0) {
                std::unique_ptr<char, decltype(&g_free)> local(
                    g_filename_from_uri(uri.c_str(), nullptr, nullptr), g_free);
                if (local && local.get()[0] != '\0') {
                    path = local.get();
                }
            }
            if (!path.empty()) {
                if (!first) {
                    payload.push_back('\0');
                }
                payload.append(path);
                first = false;
            }
        }
        if (payload.empty()) {
            return gtk4_write_dialog_payload("GTK4 file dialog returned no paths", out_buf, out_cap, out_len, kKovaDialogError);
        }
        return gtk4_write_dialog_payload(payload, out_buf, out_cap, out_len, kKovaDialogAccepted);
    } catch (...) {
        return gtk4_write_dialog_payload("unhandled exception in GTK4 file dialog", out_buf, out_cap, out_len, kKovaDialogError);
    }
#endif
}
