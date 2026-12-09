#pragma once

#include "kova/runtime/rt_stackless.h"

#if !defined(__wasm__)
kova_async_frame_hdr_t** kova_async_frame_slot(void);
#endif

#if !defined(KOVA_WASM_MINIMAL)
void kova_async_slab_read_stats(kova_sl_stats_t* stats);
#endif
