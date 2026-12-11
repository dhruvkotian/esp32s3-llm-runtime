// SPDX-License-Identifier: GPL-3.0-only
// M4-I2 ESP32-S3 adapter for the security-generation state machine.
//
// This milestone is read-only. The adapter reads the raw SECURE_VERSION field
// and decodes it with the pure policy. The advancement entry point exists so
// callers have one place to route a burn, but it is disabled: it returns
// ESP_ERR_NOT_SUPPORTED and calls no eFuse write API. Physical advancement is a
// later milestone, gated on the host qualification of the recovery logic.

#ifndef M4_GENERATION_S3_H
#define M4_GENERATION_S3_H

#include "esp_err.h"

#include "m4_generation.h"

// Reads EFUSE_BLK0 bits 142..157 and decodes the unary generation. Returns
// ESP_ERR_INVALID_RESPONSE when the field cannot be read.
esp_err_t m4_gen_s3_read_secure_version(uint16_t *raw);

// Convenience wrapper over read_secure_version + m4_anchor_decode.
esp_err_t m4_gen_s3_read_anchor(m4_anchor_t *anchor);

// False in M4-I2. Kept as an explicit query so a caller cannot assume a burn
// path exists.
bool m4_gen_s3_advance_enabled(void);

// Disabled in M4-I2. Returns ESP_ERR_NOT_SUPPORTED for every target and never
// writes an eFuse. The generation policy still rejects a target above 16 before
// this point.
esp_err_t m4_gen_s3_advance_secure_version(unsigned target_generation);

#endif
