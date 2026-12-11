# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 D_UNWRAP device port.
#
# Compile-only mapping of the pure record core onto mbedTLS AES-256-GCM, the
# hardware TRNG and the HMAC peripheral. It reads no eFuse field, writes no
# flash and performs no irreversible operation. Execution stays BLOCKED until
# the hardware qualification procedure passes.

idf_component_register(
    SRCS
        "m4_unwrap_port.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        m4_provisioning
        mbedtls
        esp_hw_support
        heap
)
