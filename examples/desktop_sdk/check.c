#include <kova/ffi/kova_ui_host_abi.h>

int main(void) {
    return kova_ui_host_abi_version() == KOVA_UI_ABI_VERSION ? 0 : 1;
}
