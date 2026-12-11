// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 D_UNWRAP storage record.
//
// This module implements the on-flash record from docs/M4-PROVISIONING.md
// sections 3.4 and 3.4.1. It is pure: it has no flash, eFuse or mbedTLS
// dependency. The caller supplies a m4_unwrap_aead_t that maps seal/open to
// AES-256-GCM and random() to the hardware TRNG. The host fixture supplies a
// deterministic test AEAD, and the device adapter maps the same calls to
// mbedTLS.
//
// The record binds the 28-byte header, the 19-byte domain string and the
// ciphertext under one tag. The padding to a 16-byte boundary is a storage
// artifact and is never authenticated. The loader also requires the tail of the
// partition to be physically erased (0xFF), which stops a second record from
// being appended as a fallback.

#ifndef M4_UNWRAP_H
#define M4_UNWRAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define M4_UNWRAP_MAGIC0 'M'
#define M4_UNWRAP_MAGIC1 '4'
#define M4_UNWRAP_MAGIC2 'U'
#define M4_UNWRAP_MAGIC3 'B'

#define M4_UNWRAP_FORMAT_VERSION 1u
#define M4_UNWRAP_DEVICE_KEY_GENERATION 1u
#define M4_UNWRAP_KEY_ALGORITHM_RSA3072_PKCS8 1u

#define M4_UNWRAP_HEADER_BYTES 28u
#define M4_UNWRAP_TAG_BYTES 16u
#define M4_UNWRAP_NONCE_BYTES 12u
#define M4_UNWRAP_MIN_CIPHERTEXT 1u
#define M4_UNWRAP_MAX_CIPHERTEXT 2048u
#define M4_UNWRAP_PARTITION_BYTES 4096u

#define M4_UNWRAP_DOMAIN "m4/d-unwrap-blob/v1"
#define M4_UNWRAP_DOMAIN_BYTES 19u
#define M4_UNWRAP_AAD_BYTES (M4_UNWRAP_DOMAIN_BYTES + M4_UNWRAP_HEADER_BYTES)

#define M4_UNWRAP_MAX_BLOB_BYTES \
    (M4_UNWRAP_HEADER_BYTES + M4_UNWRAP_MAX_CIPHERTEXT + M4_UNWRAP_TAG_BYTES)
#define M4_UNWRAP_MAX_STORED_BYTES 2096u

// The provisioning ledger refuses to exceed 2^20 seals for one generation,
// far below the GCM birthday bound.
#define M4_UNWRAP_MAX_SEALS 1048576ull

#define M4_DS_PARTITION_BYTES 4096u
// ESP-IDF 5.4.4 on the S3 uses ESP_DS_SIGNATURE_MAX_BIT_LEN 4096, so
// sizeof(esp_ds_data_t) is 1604 bytes.
#define M4_DS_S3_RECORD_BYTES 1604u

typedef struct {
    uint8_t magic[4];
    uint16_t format_version;
    uint16_t device_key_generation;
    uint8_t key_algorithm;
    uint8_t flags;
    uint8_t nonce[M4_UNWRAP_NONCE_BYTES];
    uint16_t reserved;
    uint32_t ciphertext_len;
} m4_unwrap_header_t;

// Tracks the seal ledger: a seal counter and the last nonce, so the sealer can
// refuse to reuse a nonce or exceed the per-generation limit.
typedef struct {
    uint64_t seals;
    uint8_t last_nonce[M4_UNWRAP_NONCE_BYTES];
    bool have_last_nonce;
} m4_unwrap_seal_state_t;

typedef struct {
    void *ctx;
    // AES-256-GCM seal. Writes ciphertext_len bytes and a 16-byte tag.
    bool (*seal)(void *ctx, const uint8_t key[32],
                 const uint8_t nonce[M4_UNWRAP_NONCE_BYTES],
                 const uint8_t *aad, size_t aad_len, const uint8_t *plain,
                 size_t plain_len, uint8_t *cipher,
                 uint8_t tag[M4_UNWRAP_TAG_BYTES]);
    // AES-256-GCM open. Verifies the tag in constant time before writing any
    // plaintext. Returns false on any failure.
    bool (*open)(void *ctx, const uint8_t key[32],
                 const uint8_t nonce[M4_UNWRAP_NONCE_BYTES],
                 const uint8_t *aad, size_t aad_len, const uint8_t *cipher,
                 size_t cipher_len, const uint8_t tag[M4_UNWRAP_TAG_BYTES],
                 uint8_t *plain);
    // Fill out with len random bytes.
    bool (*random)(void *ctx, uint8_t *out, size_t len);
} m4_unwrap_aead_t;

// Canonical big-endian header encoding.
void m4_unwrap_header_encode(const m4_unwrap_header_t *header,
                             uint8_t out[M4_UNWRAP_HEADER_BYTES]);
bool m4_unwrap_header_decode(const uint8_t in[M4_UNWRAP_HEADER_BYTES],
                             m4_unwrap_header_t *header);

// Validates the magic, the format, the algorithm, the flags, the reserved
// field and the ciphertext length. `expected_generation` is the active
// device_key_generation from the provisioning record. Returns false and sets
// *why on any mismatch.
bool m4_unwrap_header_validate(const m4_unwrap_header_t *header,
                               uint32_t expected_generation,
                               const char **why);

// L_blob = 28 + ciphertext_len + 16, L_stored = align_up(L_blob, 16).
bool m4_unwrap_layout(const m4_unwrap_header_t *header, size_t *l_blob,
                      size_t *l_stored);

// The 47-byte AAD: the 19-byte domain string followed by the 28-byte header.
void m4_unwrap_build_aad(const m4_unwrap_header_t *header,
                         uint8_t out[M4_UNWRAP_AAD_BYTES]);

void m4_unwrap_seal_state_init(m4_unwrap_seal_state_t *state);

// Seal plaintext into the stored record. `out_cap` must be at least the
// aligned L_stored. On success *out_stored_len is L_stored and the bytes in
// [L_blob, L_stored) are zero. The caller then writes exactly L_stored bytes.
bool m4_unwrap_seal(const m4_unwrap_aead_t *aead, const uint8_t kwrap[32],
                    m4_unwrap_seal_state_t *state, const uint8_t *plain,
                    size_t plain_len, uint8_t *out, size_t out_cap,
                    size_t *out_stored_len, m4_unwrap_header_t *header);

// Open a stored record. `stored_len` must be the aligned L_stored. `raw_tail`
// is the physical read of [L_stored, partition_size) and must be all 0xFF.
// On failure the output buffer is zeroed up to plain_cap.
bool m4_unwrap_open(const m4_unwrap_aead_t *aead, const uint8_t kwrap[32],
                    const uint8_t *stored, size_t stored_len,
                    size_t partition_size, const uint8_t *raw_tail,
                    size_t raw_tail_len, uint8_t *plain, size_t plain_cap,
                    size_t *plain_len, m4_unwrap_header_t *header);

// DS parameter storage: L_ds = align_up(record_bytes, 16).
bool m4_ds_layout(size_t record_bytes, size_t *stored_bytes);

// The m4ds mirror rule: the first record_bytes are the record, the padding is
// zero and [stored_len, partition_size) is physically erased.
bool m4_ds_validate(const uint8_t *stored, size_t stored_len,
                    size_t record_bytes, size_t partition_size,
                    const uint8_t *raw_tail, size_t raw_tail_len,
                    const char **why);

#ifdef __cplusplus
}
#endif

#endif
