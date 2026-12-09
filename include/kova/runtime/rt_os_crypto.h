#pragma once

#include "kova/runtime/rt_io.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    KOVA_OS_ERROR = -1,
    KOVA_OS_INVALID = -2,
    KOVA_OS_BUSY = -3,
    KOVA_OS_CANCELED = -4,
    KOVA_OS_CLOSED = -5,
};

/* One process-wide watcher and one in-flight wait. A positive handle is a
 * generation token. Close restores the previous handlers and wakes a waiter.
 * Wait returns a signal number, zero at its deadline, or a negative status. */
int64_t kova_signal_watch_shutdown(void);
int64_t kova_signal_wait(int64_t watcher, uint64_t deadline_ns, kova_cancel_state_t* cancel);
int64_t kova_signal_wait_current(int64_t watcher, int64_t deadline_ns);
int32_t kova_signal_notify_test(int32_t sig);
int32_t kova_signal_trigger_for_test(int64_t watcher, int32_t sig);
void kova_signal_close(int64_t watcher);


typedef struct {
    uint8_t* data;
    size_t len;
    size_t capacity;
} kova_process_bytes_t;

typedef struct {
    int64_t exit_code;
    int32_t signal_num; /* Zero on normal exit. */
    bool timed_out;
    kova_process_bytes_t stdout_bytes;
    kova_process_bytes_t stderr_bytes;
} kova_process_output_t;

/* argv is NULL-terminated. The child inherits the environment, with stdin
 * connected to the null device. The timeout is relative, zero = unlimited.
 * max_bytes is shared by both streams. Data beyond it is drained and dropped.
 * On success, release the captured output with kova_process_output_destroy. */
int32_t kova_process_run(const char* const argv[], size_t max_bytes, uint64_t timeout_ns,
                         kova_cancel_state_t* cancel, kova_process_output_t* output);
int32_t kova_process_run_at(const char* const argv[], const char* directory, size_t max_bytes,
                            uint64_t timeout_ns, kova_cancel_state_t* cancel, kova_process_output_t* output);
void kova_process_output_destroy(kova_process_output_t* output);

/* Kova FFI builder. String slots are copied and reject embedded NUL bytes. */
int64_t kova_process_capture_create(int64_t argc);
int32_t kova_process_capture_arg(int64_t handle, int64_t index, const char* arg, int64_t length);
int32_t kova_process_capture_run(int64_t handle, int64_t max_bytes, int64_t timeout_ns);
int64_t kova_process_capture_length(int64_t handle, int32_t stream);
int64_t kova_process_capture_copy(int64_t handle, int32_t stream, int64_t buffer);
int64_t kova_process_capture_exit_code(int64_t handle);
int32_t kova_process_capture_signal(int64_t handle);
int32_t kova_process_capture_timed_out(int64_t handle);
void kova_process_capture_destroy(int64_t handle);


enum {
    KOVA_CRYPTO_INVALID = -1,
    KOVA_CRYPTO_SYSTEM = -2,
    KOVA_CRYPTO_BACKEND = -3,
    KOVA_CRYPTO_AUTH = -4,
};

enum {
    KOVA_SHA256_SIZE = 32,
    KOVA_HKDF_SHA256_MAX = 255 * KOVA_SHA256_SIZE,
    KOVA_CHACHA20_KEY_SIZE = 32,
    KOVA_CHACHA20_NONCE_SIZE = 12,
    KOVA_POLY1305_TAG_SIZE = 16,
};

/* Return 0 on success or a KOVA_CRYPTO_* error. Empty spans may be NULL.
 * Output parameters must have the documented capacity and must not overlap
 * input spans. The AEAD output is ciphertext followed by its 16-byte tag.
 * Open clears the entire plaintext span on authentication failure. */
int32_t kova_crypto_random_bytes(uint8_t* out, size_t len);
int32_t kova_crypto_hkdf_sha256_extract(const uint8_t* salt, size_t salt_len,
                                      const uint8_t* ikm, size_t ikm_len, uint8_t prk[32]);
int32_t kova_crypto_hkdf_sha256_expand(const uint8_t* prk, size_t prk_len,
                                     const uint8_t* info, size_t info_len, uint8_t* out, size_t len);
int32_t kova_crypto_hkdf_sha256(const uint8_t* salt, size_t salt_len,
                              const uint8_t* ikm, size_t ikm_len, const uint8_t* info,
                              size_t info_len, uint8_t* out, size_t len);
int32_t kova_crypto_chacha20_poly1305_seal(const uint8_t key[32], const uint8_t nonce[12],
                                        const uint8_t* aad, size_t aad_len,
                                        const uint8_t* plain, size_t len, uint8_t* sealed);
int32_t kova_crypto_chacha20_poly1305_open(const uint8_t key[32], const uint8_t nonce[12],
                                        const uint8_t* aad, size_t aad_len,
                                        const uint8_t* sealed, size_t len, uint8_t* plain);

/* Buffer handles borrow std.bytes storage. Success commits the output length.
 * Failure clears output from a prior call and leaves its length zero. */
int32_t kova_crypto_random_buffer(int64_t out);
int32_t kova_crypto_hkdf_extract_buffer(int64_t salt, int64_t ikm, int64_t out);
int32_t kova_crypto_hkdf_expand_buffer(int64_t prk, int64_t info, int64_t out);
int32_t kova_crypto_aead_buffer(int32_t seal, int64_t key, int64_t nonce, int64_t aad,
                               int64_t input, int64_t out);
void kova_crypto_wipe_buffer(int64_t out);


/* HS256 signs the exact compact JWS signing input. Output is the canonical
 * 43-character base64url signature. Verification compares it in constant time. */
int32_t kova_crypto_jwt_signature(const char* signing_input, int64_t input_len,
                                  const char* secret, int64_t secret_len, int64_t out);
int32_t kova_crypto_jwt_verify_signature(const char* token, int64_t token_len, int64_t input_len,
                                         const char* secret, int64_t secret_len);
int64_t kova_crypto_jwt_find_dot(const char* text, int64_t len, int64_t start);
/* Encode or decode a segment into a caller-sized Bytes buffer using the
 * unpadded RFC 4648 URL-safe alphabet. */
int32_t kova_crypto_jwt_base64url(int32_t encode, const char* text, int64_t len,
                                 int64_t start, int64_t end, int64_t out);
/* Compare an exact JSON decimal to a positive Unix second. Returns -1, 0,
 * 1 for the ordering or 2 for invalid input. */
int32_t kova_crypto_jwt_compare_date(const char* text, int64_t len, int64_t now);

#ifdef __cplusplus
}
#endif
