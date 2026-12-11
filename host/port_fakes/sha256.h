// SPDX-License-Identifier: GPL-3.0-only
// Self-contained SHA-256 and HMAC-SHA256 for the host port probes.
//
// This is a test oracle, not product code. It is checked against Python's
// hashlib in the gate scripts, so the probes can compare the ports' output to
// an independent implementation.

#ifndef FAKE_SHA256_H
#define FAKE_SHA256_H

#include <stddef.h>
#include <stdint.h>

void fake_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void fake_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *msg,
                      size_t msg_len, uint8_t out[32]);

#endif
