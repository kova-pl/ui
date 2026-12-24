#include "kova/pal/kova_render_pal.h"

/* Standalone tools report unavailable GPU capture instead of silently falling back. */
#if defined(KOVA_CLI_NO_GPU) || (!defined(__APPLE__) && !defined(_WIN32))
bool kova_pal_gpu_offscreen_probe(void) { return false; }
extern "C" uint32_t kova_pal_gpu_offscreen_driver_kind(void) { return 0; }
bool kova_pal_gpu_offscreen_replay_rgba(uint8_t*, uint32_t, uint32_t, uint32_t,
    const uint8_t*, size_t, const float*, size_t, const kova_ui_rect_c_t*, size_t, bool) {
    return false;
}
#endif
