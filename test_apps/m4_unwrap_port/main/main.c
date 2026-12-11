// SPDX-License-Identifier: GPL-3.0-only
// Compile-only entry point for the D_UNWRAP device port.
//
// The build links the port against the pure record core and checks the fixed
// sizes at compile time. It never derives K_wrap and never runs AES-GCM, so a
// compile-check image that is accidentally flashed touches no HMAC block and
// no key material.

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "m4_unwrap.h"
#include "m4_unwrap_port.h"

#if !defined(ESP_PLATFORM)
#error "the D_UNWRAP port compile check requires ESP-IDF"
#endif

_Static_assert(M4_UNWRAP_PORT_KEY_BYTES == 32u, "K_wrap must be 32 bytes");
_Static_assert(M4_UNWRAP_NONCE_BYTES == 12u, "the nonce must be 12 bytes");
_Static_assert(M4_UNWRAP_TAG_BYTES == 16u, "the tag must be 16 bytes");
_Static_assert(M4_UNWRAP_PORT_KWRAP_DOMAIN_BYTES == 16u,
               "the K_wrap domain must be 16 bytes");

static void require(bool condition)
{
    if (!condition) {
        __builtin_trap();
    }
}

void app_main(void)
{
    const m4_unwrap_aead_t *aead = m4_unwrap_port_aead();

    require(aead != NULL);
    require(aead->seal != NULL);
    require(aead->open != NULL);
    require(aead->random != NULL);

    m4_unwrap_header_t header;
    memset(&header, 0, sizeof(header));
    header.magic[0] = M4_UNWRAP_MAGIC0;
    header.magic[1] = M4_UNWRAP_MAGIC1;
    header.magic[2] = M4_UNWRAP_MAGIC2;
    header.magic[3] = M4_UNWRAP_MAGIC3;
    header.format_version = M4_UNWRAP_FORMAT_VERSION;
    header.device_key_generation = M4_UNWRAP_DEVICE_KEY_GENERATION;
    header.key_algorithm = M4_UNWRAP_KEY_ALGORITHM_RSA3072_PKCS8;
    header.ciphertext_len = 1u;

    size_t l_blob = 0;
    size_t l_stored = 0;
    require(m4_unwrap_layout(&header, &l_blob, &l_stored));
    require(l_blob == M4_UNWRAP_HEADER_BYTES + 1u + M4_UNWRAP_TAG_BYTES);
    require(l_stored == 48u);

    uint8_t key[M4_UNWRAP_PORT_KEY_BYTES];
    memset(key, 0xA5, sizeof(key));
    m4_unwrap_port_zeroise(key, sizeof(key));
    for (size_t i = 0; i < sizeof(key); i++) {
        require(key[i] == 0u);
    }

    // K_wrap derivation and the GCM round trip are deliberately absent. They
    // stay BLOCKED until the hardware qualification procedure passes.
}
