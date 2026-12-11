# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 provisioning-state NVS port.
#
# Compile-only mapping of the pure two-slot state record onto NVS, the HMAC
# peripheral and mbedTLS SHA-256. It reads no eFuse field, writes no flash
# directly and performs no irreversible operation. Execution stays BLOCKED
# until the hardware qualification procedure passes.

idf_component_register(
    SRCS
        "m4_state_port.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        m4_provisioning
        nvs_flash
        mbedtls
        esp_hw_support
)
