// SPDX-License-Identifier: GPL-3.0-only
// Crypto operations used by the confidential loader.
//
// The loader logic is crypto-agnostic: the device supplies the mbedTLS
// backend, the host harness supplies a deterministic test backend. Keeping
// this boundary explicit is what lets the fail-closed ordering be tested
// without a board and without weakening the device path.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // Verify an RSA PKCS#1 v1.5 signature over SHA-256(message). `pub_pem` is
    // a NUL-terminated PEM public key. `expected_bytes` is the signature
    // length declared by the package; the backend must reject a key whose
    // modulus size disagrees.
    int (*verify_pkcs1_sha256)(const char *pub_pem, const uint8_t *msg,
                               size_t msg_len, const uint8_t *sig,
                               size_t sig_len, size_t expected_bytes);

    // Unwrap a 32-byte DEK with RSA-OAEP-SHA256. `priv_pem` is a NUL-terminated
    // PEM private key.
    int (*unwrap_oaep_sha256)(const char *priv_pem, const uint8_t *env,
                              size_t env_len, uint8_t out[32]);

    // RFC 5869 HKDF with SHA-256 and a 32-byte output.
    int (*hkdf_sha256)(const uint8_t *ikm, size_t ikm_len,
                       const uint8_t *salt, size_t salt_len,
                       const uint8_t *info, size_t info_len,
                       uint8_t out[32]);

    // HMAC-SHA256 over a || b, without concatenating the two ranges.
    int (*hmac_sha256)(const uint8_t *key, size_t key_len,
                       const uint8_t *a, size_t a_len,
                       const uint8_t *b, size_t b_len, uint8_t out[32]);

    // AES-256-CTR, in place. `counter` is the 16-byte initial counter block.
    int (*aes256_ctr)(const uint8_t key[32], const uint8_t counter[16],
                      uint8_t *buf, size_t len);

    // Optional keyed-context fast path for the tile pipeline. When present, a
    // reader opens one context per entry and authenticates or decrypts every
    // tile through it. `hmac_verify` must perform a complete HMAC over a || b
    // with a message state derived from the keyed context, so every tile is
    // still authenticated; `aes_ctr_ctx` must use only the bound key and the
    // per-tile counter, so every tile still has its own keystream. When these
    // are NULL the loader uses the one-shot calls above, and the result and
    // fail-closed ordering are identical.
    int (*hmac_open)(void **ctx, const uint8_t *key, size_t key_len);
    int (*hmac_verify)(void *ctx, const uint8_t *a, size_t a_len,
                       const uint8_t *b, size_t b_len, uint8_t out[32]);
    void (*hmac_close)(void *ctx);

    int (*aes_open)(void **ctx, const uint8_t key[32]);
    int (*aes_ctr_ctx)(void *ctx, const uint8_t counter[16], uint8_t *buf,
                       size_t len);
    void (*aes_close)(void *ctx);
} rt_sec_crypto_ops_t;

// Device backend. Defined in rt_sec_crypto_mbedtls.c, which is compiled only
// by the ESP-IDF component build.
extern const rt_sec_crypto_ops_t rt_sec_crypto_mbedtls;

#ifdef __cplusplus
}
#endif
