// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 D_UNWRAP device port.
//
// This is the ESP-IDF mapping of the pure m4_unwrap.c operations table. It
// supplies AES-256-GCM through mbedTLS, random bytes from the hardware TRNG
// and K_wrap from the HMAC peripheral. It reads no eFuse field directly, writes
// no flash and performs no irreversible operation.
//
// The port is compile-checked, not board-qualified. K_wrap derivation and the
// GCM round trip stay BLOCKED until the hardware qualification procedure in
// docs/M4-I3-HARDWARE-QUALIFICATION.md passes on a sacrificial board.

#ifndef M4_UNWRAP_PORT_H
#define M4_UNWRAP_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "m4_unwrap.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M4_UNWRAP_PORT_KEY_BYTES 32u
// K_wrap = HMAC-SHA256(D_ROOT, "m4/unwrap-key/v1"), section 3.4.
#define M4_UNWRAP_PORT_KWRAP_DOMAIN "m4/unwrap-key/v1"
#define M4_UNWRAP_PORT_KWRAP_DOMAIN_BYTES 16u
// D_ROOT lives in eFuse KEY2 and is used only through the HMAC peripheral.
#define M4_UNWRAP_PORT_HMAC_KEY 2

// The mbedTLS AES-256-GCM and hardware-TRNG operations table. The context is
// stateless; every call initialises and frees its own GCM context.
const m4_unwrap_aead_t *m4_unwrap_port_aead(void);

// Derive K_wrap through the HMAC peripheral. The eFuse block is never read by
// software. Returns false and zeroes `out` when the block is not provisioned
// for HMAC use or the peripheral rejects the request.
bool m4_unwrap_port_kwrap(uint8_t out[M4_UNWRAP_PORT_KEY_BYTES]);

// Wipe key material through a volatile pointer so the compiler cannot elide
// the stores. A null pointer with a zero length is a no-op.
void m4_unwrap_port_zeroise(void *buffer, size_t len);

#ifdef __cplusplus
}
#endif

#endif
