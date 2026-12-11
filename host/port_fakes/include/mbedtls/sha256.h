// SPDX-License-Identifier: GPL-3.0-only
// Fake mbedTLS SHA-256 API for the host state-port probe.

#ifndef FAKE_MBEDTLS_SHA256_H
#define FAKE_MBEDTLS_SHA256_H

#include <stddef.h>
#include <stdint.h>

int mbedtls_sha256(const unsigned char *input, size_t ilen,
                   unsigned char output[32], int is224);

#endif
