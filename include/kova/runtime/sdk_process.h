#pragma once

#if (defined(KOVA_SDK_USE_KEEL_ABI) && KOVA_SDK_USE_KEEL_ABI) || \
    (!defined(KOVA_SDK_USE_KEEL_ABI) && !__has_include("kova/runtime/rt_os_crypto.h") && __has_include("keel/runtime/rt_os_crypto.h"))
#include "keel/runtime/rt_os_crypto.h"

typedef keel_process_bytes_t kova_process_bytes_t;
typedef keel_process_output_t kova_process_output_t;

#ifndef kova_process_run_at
#define kova_process_run_at keel_process_run_at
#define kova_process_output_destroy keel_process_output_destroy
#endif
#else
#include "kova/runtime/rt_os_crypto.h"
#endif
