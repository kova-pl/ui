#include "kova/ffi/kova_ui_os_caps.h"
#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%s failed\n", #expr); return 1; } } while (0)

static KovaOsCapStatus echo(const KovaOsPacket *in, KovaOsPacket *out) {
    *out = *in;
    return KOVA_OS_CAP_OK;
}

int main(void) {
    const KovaOsCapsVTable *base = kova_os_caps_active();
    CHECK(base == kova_os_caps_default() && base->abi_version == 1);
    const uint8_t bytes[] = {0, 255, 1, 255};
    KovaOsPacket in = {42, KOVA_OS_RGBA, 1, 1, bytes, sizeof bytes, 9, 3}, out;
    for (int op = 0; op <= KOVA_OS_OPEN_EXTERNAL_URL; ++op) {
        out.id = 1;
        CHECK(kova_os_caps_call(op, &in, &out) == KOVA_OS_CAP_UNSUPPORTED);
        CHECK(!out.id && !out.data && !out.len);
    }
    static KovaOsCapsVTable host;
    host = *base;
    host.abi_version++;
    CHECK(kova_os_caps_register_host(&host) == KOVA_OS_CAP_INVALID_ARG);
    host = *base;
    host.poll_drop = NULL;
    CHECK(kova_os_caps_register_host(&host) == KOVA_OS_CAP_INVALID_ARG);
    CHECK(kova_os_caps_active() == base);
    host.open_window = host.poll_menu_event = host.save_file_dialog = echo;
    host.clipboard_read = host.poll_drop = host.post_notification = host.poll_deep_link = echo;
    CHECK(kova_os_caps_register_host(&host) == KOVA_OS_CAP_OK);
    CHECK(kova_os_caps_active() == &host);
    const int ops[] = {KOVA_OS_OPEN_WINDOW, KOVA_OS_POLL_MENU_EVENT, KOVA_OS_SAVE_FILE_DIALOG,
        KOVA_OS_CLIPBOARD_READ, KOVA_OS_POLL_DROP, KOVA_OS_POST_NOTIFICATION, KOVA_OS_POLL_DEEP_LINK};
    for (size_t i = 0; i < sizeof ops / sizeof *ops; ++i) {
        CHECK(kova_os_caps_call(ops[i], &in, &out) == KOVA_OS_CAP_OK);
        CHECK(out.a == 1 && out.b == 1 && out.drop_x == 9 && out.drop_y == 3);
        CHECK(out.id == 42 && out.len == 4 && out.data[1] == 255);
    }
    CHECK(kova_os_caps_call(-1, &in, &out) == KOVA_OS_CAP_INVALID_ARG);
    in.data = NULL;
    CHECK(kova_os_caps_call(0, &in, &out) == KOVA_OS_CAP_INVALID_ARG);
    CHECK(kova_os_caps_register_host(NULL) == KOVA_OS_CAP_OK);
    CHECK(kova_os_caps_active() == base);
    return 0;
}
