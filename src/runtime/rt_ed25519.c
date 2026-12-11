#include "kova/runtime/rt_ed25519.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(_MSC_VER)
#define KOVA_TLS __declspec(thread)
void kova_kview_rt_trap_fallback(int kind, const char* msg) { (void)kind; (void)msg; abort(); }
#pragma comment(linker, "/alternatename:keel_trap_with_kind=kova_kview_rt_trap_fallback")
#else
#define KOVA_TLS _Thread_local
__attribute__((weak)) void keel_trap_with_kind(int kind, const char* msg) { (void)kind; (void)msg; abort(); }
#endif
static KOVA_TLS uint64_t g_kova_rt_tls_frames[8][128]; static KOVA_TLS uint32_t g_kova_rt_tls_depth = 0;
static KOVA_TLS uint64_t g_kova_rt_leaf_scratch[16]; uintptr_t kova_rt_leaf_scratch_ptr(void) {
return (uintptr_t)&g_kova_rt_leaf_scratch[0]; } uintptr_t kova_rt_tls_frame_push(void) { if (g_kova_rt_tls_depth >= 8u) { return 0; }
uintptr_t p = (uintptr_t)&g_kova_rt_tls_frames[g_kova_rt_tls_depth][0]; ++g_kova_rt_tls_depth; return p; }
void kova_rt_tls_frame_pop(void) { if (g_kova_rt_tls_depth > 0u) { --g_kova_rt_tls_depth; } }
uint64_t kova_rt_f32_math_op(uint32_t opcode, uint32_t a_bits, uint32_t b_bits, uint32_t* out_is_bool) {
float a = 0.0f, b = 0.0f, result = 0.0f; memcpy(&a, &a_bits, sizeof(a)); memcpy(&b, &b_bits, sizeof(b)); *out_is_bool = 0; switch (opcode) {
case 0x14: result = a + b; break; case 0x15: result = a - b; break; case 0x16: result = a * b; break; case 0x17: if (b == 0.0f) {
result = (a == 0.0f || isnan(a))
? (float)NAN
: ((!!signbit(a) != !!signbit(b)) ? -(float)INFINITY : (float)INFINITY); } else { result = a / b; } break; default: *out_is_bool = 1;
return (opcode == 0x18) ? (uint64_t)(a == b) : (uint64_t)(a < b); } uint32_t out_bits = 0; memcpy(&out_bits, &result, sizeof(out_bits));
return isnan(result) ? UINT64_C(0x7fc00000) : (uint64_t)out_bits; }
uint64_t kova_rt_f64_math_op(uint32_t opcode, uint64_t a_bits, uint64_t b_bits, uint32_t* out_is_bool) {
double a = 0.0, b = 0.0, result = 0.0; memcpy(&a, &a_bits, sizeof(a)); memcpy(&b, &b_bits, sizeof(b)); *out_is_bool = 0; switch (opcode) {
case 0x14: result = a + b; break; case 0x15: result = a - b; break; case 0x16: result = a * b; break; case 0x17: if (b == 0.0) {
result = (a == 0.0 || isnan(a))
? (double)NAN
: ((!!signbit(a) != !!signbit(b)) ? -(double)INFINITY : (double)INFINITY); } else { result = a / b; } break; default: *out_is_bool = 1;
return (opcode == 0x18) ? (uint64_t)(a == b) : (uint64_t)(a < b); } uint64_t out_bits = 0; memcpy(&out_bits, &result, sizeof(out_bits));
return isnan(result) ? UINT64_C(0x7ff8000000000000) : out_bits; }
void kova_ed25519_public_key_from_seed(uint8_t public_key[32], const uint8_t seed[32]) { uint8_t seed_copy[32]; uint8_t secret_key[64];
memcpy(seed_copy, seed, sizeof(seed_copy)); crypto_ed25519_key_pair(secret_key, public_key, seed_copy);
crypto_wipe(secret_key, sizeof(secret_key)); } void kova_ed25519_sign(uint8_t signature[64], const uint8_t seed[32],
const uint8_t* message, size_t message_len) { uint8_t seed_copy[32]; uint8_t public_key[32]; uint8_t secret_key[64];
static const uint8_t empty_byte = 0; const uint8_t* msg_ptr = (message == NULL && message_len == 0) ? &empty_byte : message;
memcpy(seed_copy, seed, sizeof(seed_copy)); crypto_ed25519_key_pair(secret_key, public_key, seed_copy);
crypto_ed25519_sign(signature, secret_key, msg_ptr, message_len); crypto_wipe(secret_key, sizeof(secret_key));
crypto_wipe(public_key, sizeof(public_key)); } static bool ed25519_point_reject_small_order(const uint8_t encoded[32]) {
static const uint8_t low_order_points[][32] = { {0x01,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
{0xec,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x7f},
{0x00,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
{0x00,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x80},
{0x26,0xe8,0x95,0x8f,0xc2,0xb2,0x27,0xb0,0x45,0xc3,0xf4,0x89,0xf2,0xef,0x98,0xf0,
0xd5,0xdf,0xac,0x05,0xd3,0xc6,0x33,0x39,0xb1,0x38,0x02,0x88,0x6d,0x53,0xfc,0x05},
{0x26,0xe8,0x95,0x8f,0xc2,0xb2,0x27,0xb0,0x45,0xc3,0xf4,0x89,0xf2,0xef,0x98,0xf0,
0xd5,0xdf,0xac,0x05,0xd3,0xc6,0x33,0x39,0xb1,0x38,0x02,0x88,0x6d,0x53,0xfc,0x85},
{0xc7,0x17,0x6a,0x70,0x3d,0x4d,0xd8,0x4f,0xba,0x3c,0x0b,0x76,0x0d,0x10,0x67,0x0f,
0x2a,0x20,0x53,0xfa,0x2c,0x39,0xcc,0xc6,0x4e,0xc7,0xfd,0x77,0x92,0xac,0x03,0x7a},
{0xc7,0x17,0x6a,0x70,0x3d,0x4d,0xd8,0x4f,0xba,0x3c,0x0b,0x76,0x0d,0x10,0x67,0x0f,
0x2a,0x20,0x53,0xfa,0x2c,0x39,0xcc,0xc6,0x4e,0xc7,0xfd,0x77,0x92,0xac,0x03,0xfa}, };
for (size_t i = 0; i < sizeof(low_order_points) / sizeof(low_order_points[0]); ++i) {
if (crypto_verify32(encoded, low_order_points[i]) == 0) return true; } uint8_t y[32]; memcpy(y, encoded, 32); y[31] &= 0x7f;
if (y[31] == 0x7f) { bool all_ff = true; for (size_t i = 1; i < 31; ++i) { if (y[i] != 0xff) { all_ff = false; break; } }
if (all_ff && y[0] >= 0xed) return true; } return false; }
bool kova_ed25519_verify_parts(const uint8_t signature[64], const uint8_t public_key[32], const uint8_t* first, size_t first_len,
const uint8_t* second, size_t second_len) { if (ed25519_point_reject_small_order(public_key) ||
ed25519_point_reject_small_order(signature)) { return false; } uint8_t hash[64]; uint8_t h_ram[32]; crypto_sha512_ctx ctx;
crypto_sha512_init(&ctx); crypto_sha512_update(&ctx, signature, 32); crypto_sha512_update(&ctx, public_key, 32);
if (first_len > 0 && first != NULL) crypto_sha512_update(&ctx, first, first_len);
if (second_len > 0 && second != NULL) crypto_sha512_update(&ctx, second, second_len); crypto_sha512_final(&ctx, hash);
crypto_eddsa_reduce(h_ram, hash); crypto_wipe(hash, sizeof(hash)); return crypto_eddsa_check_equation(signature, public_key, h_ram) == 0; }
bool kova_ed25519_verify(const uint8_t signature[64], const uint8_t public_key[32], const uint8_t* message, size_t message_len) {
return kova_ed25519_verify_parts(signature, public_key, message, message_len, NULL, 0); }
