// SPDX-License-Identifier: GPL-3.0-only
// RSA-3072, DS parameter and evidence helpers for the qualification app.
//
// Only public material leaves this module: the public PEM, its SHA-256, the
// DS record, the self-test digest and the signature. The private key and the
// temporary DS HMAC key stay in RAM and are wiped by the owner.

#ifndef M4Q_CRYPTO_H
#define M4Q_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "m4_ds_params.h"

typedef struct m4q_key m4q_key_t;

// Generate an RSA-3072 keypair. Returns NULL on failure.
m4q_key_t *m4q_key_generate(void);
void m4q_key_free(m4q_key_t *key);

// Convert the key to the plaintext DS operands. 4096-bit width, 3072-bit key.
bool m4q_key_build_params(const m4q_key_t *key, m4_ds_params_t *params);

// Canonical public PEM. The station hashes exactly these bytes.
bool m4q_key_public_pem(const m4q_key_t *key, uint8_t *out, size_t cap,
                        size_t *len);

bool m4q_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

// Encrypt the plaintext operands with esp_ds_encrypt_params(). The output is
// the 1604-byte esp_ds_data_t record.
bool m4q_encrypt_params(const m4_ds_params_t *params, const uint8_t hmac_key[32],
                        const uint8_t iv[16], uint8_t record[1604]);

// Sign a 384-byte little-endian EMSA block through the DS peripheral. This only
// touches the DS peripheral, never the RSA private key in software.
bool m4q_ds_sign(const uint8_t record[1604], const uint8_t message[384],
                 uint8_t signature[384]);

// Verify a little-endian DS signature against a public PEM. This is the
// on-device independent check; the station repeats it in Linux.
bool m4q_verify_pem(const uint8_t *pem, size_t pem_len,
                    const uint8_t digest[32], const uint8_t signature[384]);

void m4q_random(uint8_t *out, size_t len);

// SHA-256("m4/ds-selftest/v1" || mac[6] || attempt_id[32]).
bool m4q_self_test_digest(const uint8_t mac[6], const uint8_t attempt_id[32],
                          uint8_t out[32]);

void m4q_wipe(void *buffer, size_t len);

#endif
