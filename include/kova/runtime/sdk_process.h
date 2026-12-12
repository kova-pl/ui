#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
typedef struct { uint8_t* data; size_t len; } kova_process_bytes_t;
typedef struct { int64_t exit_code; int32_t signal_num; bool timed_out; kova_process_bytes_t stdout_bytes, stderr_bytes; } kova_process_output_t;
int32_t keel_process_run_at(const char* const argv[], const char* dir, size_t max_b, uint64_t timeout_ns, void* cancel, kova_process_output_t* out);
void keel_process_output_destroy(kova_process_output_t* out);
#define kova_process_run_at keel_process_run_at
#define kova_process_output_destroy keel_process_output_destroy
}
#else
#include "keel/runtime/rt_os_crypto.h"
typedef keel_process_bytes_t kova_process_bytes_t; typedef keel_process_output_t kova_process_output_t;
#define kova_process_run_at keel_process_run_at
#define kova_process_output_destroy keel_process_output_destroy
#endif
