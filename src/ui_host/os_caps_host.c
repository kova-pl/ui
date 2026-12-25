#include "kova/ffi/kova_ui_os_caps.h"
#include <stdatomic.h>

static KovaOsCapStatus unsupported(const KovaOsPacket *in, KovaOsPacket *out) {
    (void)in;
    if (out) *out = (KovaOsPacket){0};
    return KOVA_OS_CAP_UNSUPPORTED;
}

static const KovaOsCapsVTable fallback = {
    .abi_version = KOVA_OS_CAPS_ABI_VERSION,
    .open_window = unsupported,
    .close_window = unsupported,
    .open_modal_sheet = unsupported,
    .dismiss_modal_sheet = unsupported,
    .focus_window = unsupported,
    .set_menu_bar = unsupported,
    .set_tray_icon = unsupported,
    .set_tray_menu = unsupported,
    .poll_menu_event = unsupported,
    .open_file_dialog = unsupported,
    .save_file_dialog = unsupported,
    .pick_directory = unsupported,
    .clipboard_read = unsupported,
    .clipboard_write = unsupported,
    .start_drag = unsupported,
    .poll_drop = unsupported,
    .accept_drop = unsupported,
    .post_notification = unsupported,
    .dismiss_notification = unsupported,
    .register_deep_link_scheme = unsupported,
    .poll_deep_link = unsupported,
    .open_external_url = unsupported,
};
static _Atomic(const KovaOsCapsVTable *) active = &fallback;

const KovaOsCapsVTable *kova_os_caps_default(void) { return &fallback; }
const KovaOsCapsVTable *kova_os_caps_active(void) { return atomic_load(&active); }

// Platform tables copy the validated fallback. An explicit registration wins
// even if it races the first desktop host constructor.
void kova_os_caps_install_platform(const KovaOsCapsVTable *vt) {
    const KovaOsCapsVTable *expected = &fallback;
    atomic_compare_exchange_strong(&active, &expected, vt);
}

static KovaOsCapability lookup(const KovaOsCapsVTable *vt, int32_t op) {
    switch (op) {
    case KOVA_OS_OPEN_WINDOW: return vt->open_window;
    case KOVA_OS_CLOSE_WINDOW: return vt->close_window;
    case KOVA_OS_OPEN_MODAL_SHEET: return vt->open_modal_sheet;
    case KOVA_OS_DISMISS_MODAL_SHEET: return vt->dismiss_modal_sheet;
    case KOVA_OS_FOCUS_WINDOW: return vt->focus_window;
    case KOVA_OS_SET_MENU_BAR: return vt->set_menu_bar;
    case KOVA_OS_SET_TRAY_ICON: return vt->set_tray_icon;
    case KOVA_OS_SET_TRAY_MENU: return vt->set_tray_menu;
    case KOVA_OS_POLL_MENU_EVENT: return vt->poll_menu_event;
    case KOVA_OS_OPEN_FILE_DIALOG: return vt->open_file_dialog;
    case KOVA_OS_SAVE_FILE_DIALOG: return vt->save_file_dialog;
    case KOVA_OS_PICK_DIRECTORY: return vt->pick_directory;
    case KOVA_OS_CLIPBOARD_READ: return vt->clipboard_read;
    case KOVA_OS_CLIPBOARD_WRITE: return vt->clipboard_write;
    case KOVA_OS_START_DRAG: return vt->start_drag;
    case KOVA_OS_POLL_DROP: return vt->poll_drop;
    case KOVA_OS_ACCEPT_DROP: return vt->accept_drop;
    case KOVA_OS_POST_NOTIFICATION: return vt->post_notification;
    case KOVA_OS_DISMISS_NOTIFICATION: return vt->dismiss_notification;
    case KOVA_OS_REGISTER_DEEP_LINK_SCHEME: return vt->register_deep_link_scheme;
    case KOVA_OS_POLL_DEEP_LINK: return vt->poll_deep_link;
    case KOVA_OS_OPEN_EXTERNAL_URL: return vt->open_external_url;
    default: return NULL;
    }
}

KovaOsCapStatus kova_os_caps_register_host(const KovaOsCapsVTable *vt) {
    if (!vt) vt = &fallback;
    if (vt->abi_version != KOVA_OS_CAPS_ABI_VERSION) return KOVA_OS_CAP_INVALID_ARG;
    for (int op = 0; op <= KOVA_OS_OPEN_EXTERNAL_URL; ++op)
        if (!lookup(vt, op)) return KOVA_OS_CAP_INVALID_ARG;
    atomic_store(&active, vt);
    return KOVA_OS_CAP_OK;
}

int32_t kova_os_caps_call(int32_t op, const KovaOsPacket *in, KovaOsPacket *out) {
    KovaOsCapability fn = lookup(kova_os_caps_active(), op);
    if (!fn || !out || !in || in == out || (!in->data && in->len))
        return KOVA_OS_CAP_INVALID_ARG;
    *out = (KovaOsPacket){0};
    KovaOsCapStatus status = fn(in, out);
    if (status != KOVA_OS_CAP_OK || (!out->data && out->len)) {
        *out = (KovaOsPacket){0};
        if (status == KOVA_OS_CAP_OK) return KOVA_OS_CAP_INVALID_ARG;
    }
    return status;
}
