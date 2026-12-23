#if defined(__linux__)
#include <gtk/gtk.h>
#include "kova/ffi/kova_ui_os_caps.h"

static KovaOsCapStatus open_url(const KovaOsPacket *in, KovaOsPacket *) {
    if (!in || !in->data || !in->len || in->len > G_MAXSSIZE) return KOVA_OS_CAP_INVALID_ARG;
    auto text = reinterpret_cast<const char *>(in->data);
    if (!g_utf8_validate(text, in->len, nullptr)) return KOVA_OS_CAP_INVALID_ARG;
    gchar *url = g_strndup(text, in->len);
    KovaOsCapStatus status = KOVA_OS_CAP_INVALID_ARG;
    if (g_str_has_prefix(url, "http://") || g_str_has_prefix(url, "https://")) {
        status = g_app_info_launch_default_for_uri(url, nullptr, nullptr)
            ? KOVA_OS_CAP_OK : KOVA_OS_CAP_DENIED;
    }
    g_free(url);
    return status;
}

extern "C" void kova_os_caps_install_platform(const KovaOsCapsVTable *);

extern "C" void kova_os_caps_init_gtk4(void) {
    static const KovaOsCapsVTable host = [] {
        auto table = *kova_os_caps_default();
        table.open_external_url = open_url;
        return table;
    }();
    kova_os_caps_install_platform(&host);
}
#endif
