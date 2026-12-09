#include "kova/runtime/rt_ed25519.h"

#include "monocypher-ed25519.h"
#include "monocypher.h"

#include <string.h>

void kova_ed25519_public_key_from_seed(uint8_t public_key[32], const uint8_t seed[32]) {
    uint8_t seed_copy[32];
    uint8_t secret_key[64];
    memcpy(seed_copy, seed, sizeof(seed_copy));
    crypto_ed25519_key_pair(secret_key, public_key, seed_copy);
    crypto_wipe(secret_key, sizeof(secret_key));
}

void kova_ed25519_sign(uint8_t signature[64], const uint8_t seed[32],
                       const uint8_t* message, size_t message_len) {
    uint8_t seed_copy[32];
    uint8_t public_key[32];
    uint8_t secret_key[64];
    static const uint8_t empty_byte = 0;
    const uint8_t* msg_ptr = (message == NULL && message_len == 0) ? &empty_byte : message;
    memcpy(seed_copy, seed, sizeof(seed_copy));
    crypto_ed25519_key_pair(secret_key, public_key, seed_copy);
    crypto_ed25519_sign(signature, secret_key, msg_ptr, message_len);
    crypto_wipe(secret_key, sizeof(secret_key));
    crypto_wipe(public_key, sizeof(public_key));
}

static bool ed25519_point_reject_small_order(const uint8_t encoded[32]) {
    /* Reject the neutral element (1, 0) and small-order torsion encodings explicitly
     * to preserve strict prime-order verification semantics across RFC 8032 callers. */
    static const uint8_t low_order_points[][32] = {
        {0x01,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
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
         0x2a,0x20,0x53,0xfa,0x2c,0x39,0xcc,0xc6,0x4e,0xc7,0xfd,0x77,0x92,0xac,0x03,0xfa},
    };
    for (size_t i = 0; i < sizeof(low_order_points) / sizeof(low_order_points[0]); ++i) {
        if (crypto_verify32(encoded, low_order_points[i]) == 0) return true;
    }
    /* Reject non-canonical y >= p = 2^255 - 19 */
    uint8_t y[32];
    memcpy(y, encoded, 32);
    y[31] &= 0x7f;
    if (y[31] == 0x7f) {
        bool all_ff = true;
        for (size_t i = 1; i < 31; ++i) {
            if (y[i] != 0xff) { all_ff = false; break; }
        }
        if (all_ff && y[0] >= 0xed) return true;
    }
    return false;
}

bool kova_ed25519_verify_parts(const uint8_t signature[64], const uint8_t public_key[32],
                               const uint8_t* first, size_t first_len,
                               const uint8_t* second, size_t second_len) {
    if (ed25519_point_reject_small_order(public_key) ||
        ed25519_point_reject_small_order(signature)) {
        return false;
    }
    uint8_t hash[64];
    uint8_t h_ram[32];
    crypto_sha512_ctx ctx;
    crypto_sha512_init(&ctx);
    crypto_sha512_update(&ctx, signature, 32);
    crypto_sha512_update(&ctx, public_key, 32);
    if (first_len > 0 && first != NULL) crypto_sha512_update(&ctx, first, first_len);
    if (second_len > 0 && second != NULL) crypto_sha512_update(&ctx, second, second_len);
    crypto_sha512_final(&ctx, hash);
    crypto_eddsa_reduce(h_ram, hash);
    crypto_wipe(hash, sizeof(hash));
    return crypto_eddsa_check_equation(signature, public_key, h_ram) == 0;
}

bool kova_ed25519_verify(const uint8_t signature[64], const uint8_t public_key[32],
                         const uint8_t* message, size_t message_len) {
    return kova_ed25519_verify_parts(signature, public_key, message, message_len, NULL, 0);
}
