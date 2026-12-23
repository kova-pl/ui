#ifndef KOVA_UI_OS_CAPS_H
#define KOVA_UI_OS_CAPS_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

#define KOVA_OS_CAPS_ABI_VERSION 1u
typedef enum {
    KOVA_OS_CAP_OK, KOVA_OS_CAP_CANCELLED, KOVA_OS_CAP_UNSUPPORTED,
    KOVA_OS_CAP_DENIED, KOVA_OS_CAP_INVALID_ARG, KOVA_OS_CAP_NOT_FOUND
} KovaOsCapStatus;

typedef enum {
    KOVA_OS_TEXT, KOVA_OS_PNG, KOVA_OS_FILE_URIS, KOVA_OS_RGBA
} KovaOsPayloadKind;

/* Inputs borrowed during call. Output bytes remain host-owned and readable
 * until next call on this thread. UTF-8 without terminator except binary
 * PNG/RGBA. Lists use NUL separators (file URIs, menu id/label pairs,
 * notification title/body, tray icon/tooltip, dialog title/default path).
 * id carries window/parent, menu item, drop or notification ID. a,b carry
 * pixel dimensions or accept disposition (a: 0 reject,
 * 1 copy, 2 move). Dialog a enables multiple selection. */
typedef struct {
    int64_t id, kind, a, b;
    const uint8_t *data;
    size_t len;
    int64_t drop_x, drop_y; /* poll_drop coordinates, independent of image size */
} KovaOsPacket;

typedef KovaOsCapStatus (*KovaOsCapability)(const KovaOsPacket *, KovaOsPacket *);

typedef struct {
    uint32_t abi_version;
    KovaOsCapability open_window;
    KovaOsCapability close_window;
    KovaOsCapability open_modal_sheet;
    KovaOsCapability dismiss_modal_sheet;
    KovaOsCapability focus_window;
    KovaOsCapability set_menu_bar;
    KovaOsCapability set_tray_icon;
    KovaOsCapability set_tray_menu;
    KovaOsCapability poll_menu_event;
    KovaOsCapability open_file_dialog;
    KovaOsCapability save_file_dialog;
    KovaOsCapability pick_directory;
    KovaOsCapability clipboard_read;
    KovaOsCapability clipboard_write;
    KovaOsCapability start_drag;
    KovaOsCapability poll_drop;
    KovaOsCapability accept_drop;
    KovaOsCapability post_notification;
    KovaOsCapability dismiss_notification;
    KovaOsCapability register_deep_link_scheme;
    KovaOsCapability poll_deep_link;
    KovaOsCapability open_external_url;
} KovaOsCapsVTable;

/* Immutable process-lifetime table. Copy the default table before overriding
 * individual slots. NULL restores the default. Invalid tables leave it intact. */
KovaOsCapStatus kova_os_caps_register_host(const KovaOsCapsVTable *vt);
const KovaOsCapsVTable *kova_os_caps_active(void);
const KovaOsCapsVTable *kova_os_caps_default(void);

/* Stable operation numbers for foreign callers, in v1 table order. */
typedef enum {
    KOVA_OS_OPEN_WINDOW = 0,
    KOVA_OS_CLOSE_WINDOW = 1,
    KOVA_OS_OPEN_MODAL_SHEET = 2,
    KOVA_OS_DISMISS_MODAL_SHEET = 3,
    KOVA_OS_FOCUS_WINDOW = 4,
    KOVA_OS_SET_MENU_BAR = 5,
    KOVA_OS_SET_TRAY_ICON = 6,
    KOVA_OS_SET_TRAY_MENU = 7,
    KOVA_OS_POLL_MENU_EVENT = 8,
    KOVA_OS_OPEN_FILE_DIALOG = 9,
    KOVA_OS_SAVE_FILE_DIALOG = 10,
    KOVA_OS_PICK_DIRECTORY = 11,
    KOVA_OS_CLIPBOARD_READ = 12,
    KOVA_OS_CLIPBOARD_WRITE = 13,
    KOVA_OS_START_DRAG = 14,
    KOVA_OS_POLL_DROP = 15,
    KOVA_OS_ACCEPT_DROP = 16,
    KOVA_OS_POST_NOTIFICATION = 17,
    KOVA_OS_DISMISS_NOTIFICATION = 18,
    KOVA_OS_REGISTER_DEEP_LINK_SCHEME = 19,
    KOVA_OS_POLL_DEEP_LINK = 20,
    KOVA_OS_OPEN_EXTERNAL_URL = 21,
} KovaOsOperation;
int32_t kova_os_caps_call(int32_t op, const KovaOsPacket *in, KovaOsPacket *out);

#if defined(__APPLE__)
void kova_os_caps_init_macos(void);
#elif defined(_WIN32)
void kova_os_caps_init_win32(void);
#elif defined(__linux__)
void kova_os_caps_init_gtk4(void);
#endif
#ifdef __cplusplus
}
#endif
#endif
