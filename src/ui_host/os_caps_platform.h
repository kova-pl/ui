#pragma once
#include "kova/ffi/kova_ui_os_caps.h"

#ifdef __cplusplus
extern "C" {
#endif
/* Install the platform fallback without replacing an explicit registration. */
void kova_os_caps_install_platform(const KovaOsCapsVTable *vt);
#ifdef __cplusplus
}
#endif
