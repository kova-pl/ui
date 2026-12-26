#pragma once
#include "kova/ffi/kova_ui_os_caps.h"

#ifdef __cplusplus
static inline KovaOsCapsVTable platform_caps(KovaOsCapability open_url) {
    auto table = *kova_os_caps_default();
    table.open_external_url = open_url;
    return table;
}
extern "C"
#endif
void kova_os_caps_install_platform(const KovaOsCapsVTable *vt);
