// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 DS parameter conversion.
//
// Converts an RSA private key into the plaintext operands that
// esp_ds_encrypt_params() consumes. ESP-IDF 5.4.4 exposes the destination
// structure but no public function that builds it from a raw key, so this
// module fills that gap for the qualification firmware.
//
// The arithmetic is the reference conversion used by Espressif's own host
// tooling (espressif/esp_secure_cert_mgr, tools/esp_secure_cert/configure_ds.py,
// calculate_rsa_ds_params) and by ESP-IDF's DS test generator:
//
//   Y       = d
//   M       = n
//   Rb      = 2^(2 * key_bits) mod n
//   M_prime = (-n^-1) mod 2^32
//   length  = key_bits / 32 - 1
//
// Y, M and Rb are little-endian and zero padded to the target's maximum
// operand width. On the ESP32-S3 that width is 4096 bits, so a 3072-bit key
// still occupies 512 bytes per operand. Getting that padding wrong is exactly
// the kind of defect that only shows up when the peripheral is used, which is
// why the host fixture checks it byte-for-byte.
//
// This module is pure: no eFuse, flash, mbedTLS or esp_ds dependency. It is
// not a production key path. It is qualification-only and takes a key that the
// caller generated in RAM.

#ifndef M4_DS_PARAMS_H
#define M4_DS_PARAMS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define M4_DS_PARAMS_MAX_BITS 4096u
#define M4_DS_PARAMS_MAX_BYTES (M4_DS_PARAMS_MAX_BITS / 8u)
#define M4_DS_PARAMS_MAX_WORDS (M4_DS_PARAMS_MAX_BITS / 32u)

typedef enum {
    M4_DS_PARAMS_OK = 0,
    M4_DS_PARAMS_ERR_NULL,
    M4_DS_PARAMS_ERR_KEY_BITS,     // key_bits is not 1024, 2048, 3072 or 4096
    M4_DS_PARAMS_ERR_WIDTH,        // max_bits is smaller than key_bits or too large
    M4_DS_PARAMS_ERR_MODULUS_LEN,  // n_len is not key_bits / 8
    M4_DS_PARAMS_ERR_MODULUS,      // n is even or does not have key_bits bits
    M4_DS_PARAMS_ERR_EXPONENT,     // d is zero, too long, or not less than n
} m4_ds_params_status_t;

// Field order and word width match esp_ds_p_data_t, so the device adapter can
// copy it after a compile-time size and offset check. The core does not include
// esp_ds.h and stays host-testable.
typedef struct {
    uint32_t y[M4_DS_PARAMS_MAX_WORDS];   // Y = d
    uint32_t m[M4_DS_PARAMS_MAX_WORDS];   // M = n
    uint32_t rb[M4_DS_PARAMS_MAX_WORDS];  // Rb = 2^(2 * key_bits) mod n
    uint32_t m_prime;                     // M' = -n^-1 mod 2^32
    uint32_t length;                      // key_bits / 32 - 1
} m4_ds_params_t;

// n_be and d_be are big-endian unsigned integers. n_be must be exactly
// key_bits / 8 bytes with the top bit set. d_be may be shorter but must be less
// than n. The output is fully overwritten on success and zeroed on failure.
m4_ds_params_status_t m4_ds_params_from_rsa(const uint8_t *n_be, size_t n_len,
                                            const uint8_t *d_be, size_t d_len,
                                            unsigned key_bits, unsigned max_bits,
                                            m4_ds_params_t *out);

// Reject a parameter set whose operands do not fit the declared width. This is
// a cheap guard for callers that received a struct from storage.
bool m4_ds_params_valid(const m4_ds_params_t *params, unsigned key_bits,
                        unsigned max_bits);

const char *m4_ds_params_status_name(m4_ds_params_status_t status);

#ifdef __cplusplus
}
#endif

#endif
