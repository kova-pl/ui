#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { KOVA_ED25519_SEED_SIZE = 32, KOVA_ED25519_PUBLIC_KEY_SIZE = 32, KOVA_ED25519_SIGNATURE_SIZE = 64, };
void kova_ed25519_public_key_from_seed(uint8_t public_key[KOVA_ED25519_PUBLIC_KEY_SIZE], const uint8_t seed[KOVA_ED25519_SEED_SIZE]);
void kova_ed25519_sign(uint8_t signature[KOVA_ED25519_SIGNATURE_SIZE], const uint8_t seed[KOVA_ED25519_SEED_SIZE],
const uint8_t* message, size_t message_len); bool kova_ed25519_verify(const uint8_t signature[KOVA_ED25519_SIGNATURE_SIZE],
const uint8_t public_key[KOVA_ED25519_PUBLIC_KEY_SIZE], const uint8_t* message, size_t message_len);
bool kova_ed25519_verify_parts(const uint8_t signature[KOVA_ED25519_SIGNATURE_SIZE], const uint8_t public_key[KOVA_ED25519_PUBLIC_KEY_SIZE],
const uint8_t* first, size_t first_len, const uint8_t* second, size_t second_len);
#ifdef __cplusplus
}
#endif
