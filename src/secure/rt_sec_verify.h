// SPDX-License-Identifier: GPL-3.0-only
// Manifest verifier and key manager. See docs/MODEL-PACKAGE-FORMAT.md.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "secure/rt_sec_crypto.h"
#include "secure/rt_sec_format.h"

#ifdef __cplusplus
extern "C" {
#endif

// Verify the publisher signature over manifest[0 : signature_offset]. The
// signature must be checked before the envelope is unwrapped or any payload
// byte is trusted.
int rt_sec_verify_publisher(const rt_sec_package_t *pkg,
                            const char *publisher_pem,
                            const rt_sec_crypto_ops_t *ops);

typedef struct {
    uint8_t k_enc[RT_SEC_DEK_BYTES];
    uint8_t k_mac[RT_SEC_DEK_BYTES];
    bool ready;
} rt_sec_keys_t;

// Unwrap the envelope with the device private key, then derive the package
// encryption and authentication keys with HKDF-SHA256. The DEK is wiped as
// soon as the two keys are derived. Call only after the publisher signature
// has been verified.
int rt_sec_keys_open(rt_sec_keys_t *keys, const rt_sec_package_t *pkg,
                     const char *device_priv_pem,
                     const rt_sec_crypto_ops_t *ops);

void rt_sec_keys_wipe(rt_sec_keys_t *keys);

#ifdef __cplusplus
}
#endif
