// SPDX-License-Identifier: GPL-3.0-only
// Tile verifier/decryptor and artifact reconstruction.
//
// A tile is authenticated before it is decrypted. Plaintext is appended only
// after its tag has been checked. If an entry root or the package root fails,
// every byte written for the failing entry (and, at the reconstruction layer,
// the whole destination) is wiped before the error is returned.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "secure/rt_sec_crypto.h"
#include "secure/rt_sec_format.h"
#include "secure/rt_sec_payload.h"
#include "secure/rt_sec_verify.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
} rt_sec_out_t;

// Verify one entry's tile tags and entry root. When `out` is non-NULL the
// verified plaintext is appended to it; when it is NULL the entry is verified
// without decrypting, which is what a selective check needs.
//
// `tile_buf` must hold pkg->tile_size + RT_SEC_TAG_BYTES bytes. It is wiped
// on every path. On failure any bytes appended for this entry are wiped and
// out->len is restored.
int rt_sec_entry_verify(const rt_sec_package_t *pkg,
                        const rt_sec_keys_t *keys,
                        const rt_sec_crypto_ops_t *ops,
                        const rt_sec_payload_t *payload, uint32_t entry_index,
                        uint8_t *tile_buf, size_t tile_cap,
                        rt_sec_out_t *out, uint8_t root_out[32]);

// Verify every entry's tile tags and entry root without decrypting, fold the
// ordered entry roots into the package root and compare it with the signed
// value. This is the completeness check for streaming execution: it reads all
// ciphertext but releases no plaintext. `tile_buf` must hold
// pkg->tile_size + RT_SEC_TAG_BYTES bytes and is wiped on every path.
int rt_sec_verify_package_root(const rt_sec_package_t *pkg,
                               const rt_sec_keys_t *keys,
                               const rt_sec_crypto_ops_t *ops,
                               const rt_sec_payload_t *payload,
                               uint8_t *tile_buf, size_t tile_cap);

// Reconstruct one source artifact (0 = .m8, 1 = MOE1) into `dst`.
// Every entry in the package is authenticated, so the package root is checked
// even when only one artifact is reconstructed. Plaintext is released only for
// entries whose artifact_id matches; entries for other artifacts are verified
// without decryption. The reconstructed bytes must match the signed source
// hash carried by the artifact's source entry.
//
// `dst_sha` receives the SHA-256 of the reconstructed artifact. On failure
// `dst` is wiped and *dst_len is zero.
int rt_sec_reconstruct(const rt_sec_package_t *pkg,
                       const rt_sec_keys_t *keys,
                       const rt_sec_crypto_ops_t *ops,
                       const rt_sec_payload_t *payload, uint16_t artifact_id,
                       uint8_t *dst, size_t dst_cap, size_t *dst_len,
                       uint8_t dst_sha[32], uint8_t *tile_buf,
                       size_t tile_cap);

#ifdef __cplusplus
}
#endif
