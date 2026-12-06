// SPDX-License-Identifier: GPL-3.0-only
// Deterministic test-only crypto backend shared by the M2 host probes.
//
// This mirrors host/make_secure_fixture.py exactly. It exists so the streaming
// loader can be driven on the host with no board, no mbedTLS and no private
// key. It is NOT the package format's crypto: the device path is
// rt_sec_crypto_mbedtls.c. Host agreement proves loader and kernel logic, not
// production cryptography.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "secure/rt_sec_crypto.h"
#include "secure/rt_sec_format.h"

static void toy_sha_parts(uint8_t out[32], const void *a, size_t alen,
                          const void *b, size_t blen, const void *c,
                          size_t clen, const void *d, size_t dlen)
{
    rt_sec_sha256_t ctx;
    rt_sec_sha256_init(&ctx);
    if (alen) rt_sec_sha256_update(&ctx, a, alen);
    if (blen) rt_sec_sha256_update(&ctx, b, blen);
    if (clen) rt_sec_sha256_update(&ctx, c, clen);
    if (dlen) rt_sec_sha256_update(&ctx, d, dlen);
    rt_sec_sha256_final(&ctx, out);
}

static int toy_verify(const char *pub_pem, const uint8_t *msg, size_t msg_len,
                      const uint8_t *sig, size_t sig_len,
                      size_t expected_bytes)
{
    if (!pub_pem || strncmp(pub_pem, "TESTPUB", 7) != 0 || !msg || !sig ||
        sig_len != 384 || expected_bytes != 384) {
        return -1;
    }
    uint8_t digest[32];
    toy_sha_parts(digest, "SIG", 3, msg, msg_len, NULL, 0, NULL, 0);
    int rc = memcmp(digest, sig, 32) == 0 ? 0 : -1;
    memset(digest, 0, sizeof(digest));
    return rc;
}

static int toy_unwrap(const char *priv_pem, const uint8_t *env,
                      size_t env_len, uint8_t out[32])
{
    if (!priv_pem || strncmp(priv_pem, "TESTPRIV", 8) != 0 || !env ||
        env_len != 384) {
        return -1;
    }
    for (int i = 0; i < 32; i++) {
        out[i] = (uint8_t)(env[i] ^ 0x5A);
    }
    return 0;
}

static int toy_hkdf(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt,
                    size_t salt_len, const uint8_t *info, size_t info_len,
                    uint8_t out[32])
{
    toy_sha_parts(out, salt, salt_len, ikm, ikm_len, info, info_len, "hkdf", 4);
    return 0;
}

static int toy_hmac(const uint8_t *key, size_t key_len, const uint8_t *a,
                    size_t a_len, const uint8_t *b, size_t b_len,
                    uint8_t out[32])
{
    toy_sha_parts(out, key, key_len, a, a_len, b, b_len, NULL, 0);
    return 0;
}

static int toy_ctr(const uint8_t key[32], const uint8_t counter[16],
                   uint8_t *buf, size_t len)
{
    uint8_t block[32];
    for (size_t base = 0; base < len; base += 32) {
        uint32_t index = (uint32_t)(base / 32);
        uint8_t be[4] = {(uint8_t)(index >> 24), (uint8_t)(index >> 16),
                         (uint8_t)(index >> 8), (uint8_t)index};
        toy_sha_parts(block, key, 32, counter, 16, be, 4, NULL, 0);
        size_t n = len - base;
        if (n > 32) {
            n = 32;
        }
        for (size_t i = 0; i < n; i++) {
            buf[base + i] ^= block[i];
        }
    }
    memset(block, 0, sizeof(block));
    return 0;
}

// Keyed fast path. The toy HMAC is SHA(key || a || b), so a context can hold
// the SHA state after the key and copy it per message. This mirrors the device
// clone path without pretending to be production HMAC.
typedef struct {
    rt_sec_sha256_t base;
} toy_hmac_ctx_t;

static int toy_hmac_open(void **out, const uint8_t *key, size_t key_len)
{
    if (!out || !key) {
        return -1;
    }
    toy_hmac_ctx_t *h = (toy_hmac_ctx_t *)calloc(1, sizeof(*h));
    if (!h) {
        return -1;
    }
    rt_sec_sha256_init(&h->base);
    if (key_len) {
        rt_sec_sha256_update(&h->base, key, key_len);
    }
    *out = h;
    return 0;
}

static int toy_hmac_verify(void *ctx, const uint8_t *a, size_t a_len,
                           const uint8_t *b, size_t b_len, uint8_t out[32])
{
    toy_hmac_ctx_t *h = (toy_hmac_ctx_t *)ctx;
    if (!h || !out) {
        return -1;
    }
    rt_sec_sha256_t s = h->base;
    if (a_len) {
        rt_sec_sha256_update(&s, a, a_len);
    }
    if (b_len) {
        rt_sec_sha256_update(&s, b, b_len);
    }
    rt_sec_sha256_final(&s, out);
    memset(&s, 0, sizeof(s));
    return 0;
}

static void toy_hmac_close(void *ctx)
{
    toy_hmac_ctx_t *h = (toy_hmac_ctx_t *)ctx;
    if (!h) {
        return;
    }
    memset(h, 0, sizeof(*h));
    free(h);
}

typedef struct {
    uint8_t key[32];
} toy_aes_ctx_t;

static int toy_aes_open(void **out, const uint8_t key[32])
{
    if (!out || !key) {
        return -1;
    }
    toy_aes_ctx_t *a = (toy_aes_ctx_t *)calloc(1, sizeof(*a));
    if (!a) {
        return -1;
    }
    memcpy(a->key, key, sizeof(a->key));
    *out = a;
    return 0;
}

static int toy_aes_ctr_ctx(void *ctx, const uint8_t counter[16], uint8_t *buf,
                           size_t len)
{
    toy_aes_ctx_t *a = (toy_aes_ctx_t *)ctx;
    if (!a) {
        return -1;
    }
    return toy_ctr(a->key, counter, buf, len);
}

static void toy_aes_close(void *ctx)
{
    toy_aes_ctx_t *a = (toy_aes_ctx_t *)ctx;
    if (!a) {
        return;
    }
    memset(a, 0, sizeof(*a));
    free(a);
}

static const rt_sec_crypto_ops_t TOY_OPS = {
    .verify_pkcs1_sha256 = toy_verify,
    .unwrap_oaep_sha256 = toy_unwrap,
    .hkdf_sha256 = toy_hkdf,
    .hmac_sha256 = toy_hmac,
    .aes256_ctr = toy_ctr,
    .hmac_open = toy_hmac_open,
    .hmac_verify = toy_hmac_verify,
    .hmac_close = toy_hmac_close,
    .aes_open = toy_aes_open,
    .aes_ctr_ctx = toy_aes_ctr_ctx,
    .aes_close = toy_aes_close,
};
