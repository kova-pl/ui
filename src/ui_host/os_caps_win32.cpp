#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#include <string>
#include "kova/ffi/kova_ui_os_caps.h"

static KovaOsCapStatus open_url(const KovaOsPacket *in, KovaOsPacket *) {
    if (!in || !in->data || !in->len || in->len > INT_MAX) return KOVA_OS_CAP_INVALID_ARG;
    try {
        std::wstring url(in->len, L'\0');
        int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            reinterpret_cast<const char *>(in->data), int(in->len), &url[0], int(in->len));
        url.resize(size);
        if (url.find(L'\0') != std::wstring::npos ||
            (url.compare(0, 7, L"http://") && url.compare(0, 8, L"https://")))
            return KOVA_OS_CAP_INVALID_ARG;
        auto result = ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(result) > 32 ? KOVA_OS_CAP_OK : KOVA_OS_CAP_DENIED;
    } catch (...) {
        return KOVA_OS_CAP_DENIED;
    }
}

extern "C" void kova_os_caps_install_platform(const KovaOsCapsVTable *);

extern "C" void kova_os_caps_init_win32(void) {
    static const KovaOsCapsVTable host = [] {
        auto table = *kova_os_caps_default();
        table.open_external_url = open_url;
        return table;
    }();
    kova_os_caps_install_platform(&host);
}
#endif
