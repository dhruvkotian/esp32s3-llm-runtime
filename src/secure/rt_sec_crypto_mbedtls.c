// SPDX-License-Identifier: GPL-3.0-only
// mbedTLS backend for the confidential loader.
//
// This file is compiled only by the ESP-IDF component. The host harness uses
// its own deterministic backend, so the host build gains no mbedTLS
// dependency and the device path stays the only one that touches keys.

#include "secure/rt_sec_crypto.h"
#include "secure/rt_sec_profile.h"

#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

#include "platform/rt_platform.h"

#include <esp_log.h>
#include <esp_random.h>
#include <mbedtls/aes.h>
#include <mbedtls/hkdf.h>
#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/sha256.h>

static const char *TAG = "rt_sec";

static void wipe(void *p, size_t bytes)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (bytes--) {
        *v++ = 0;
    }
}

// mbedtls_pk_decrypt() performs the private RSA operation, which requires an
// RNG for blinding. ESP-IDF's mbedTLS build does not enable
// MBEDTLS_USE_PSA_CRYPTO, so passing NULL here fails with BAD_INPUT_DATA.
static int rng_adapter(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    esp_fill_random(out, len);
    return 0;
}

static int verify_pkcs1_sha256(const char *pub_pem, const uint8_t *msg,
                               size_t msg_len, const uint8_t *sig,
                               size_t sig_len, size_t expected_bytes)
{
    if (!pub_pem || !msg || !sig || expected_bytes == 0) {
        return -1;
    }
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = mbedtls_pk_parse_public_key(
        &pk, (const unsigned char *)pub_pem, strlen(pub_pem) + 1);
    if (rc != 0) {
        mbedtls_pk_free(&pk);
        return -1;
    }
    if (mbedtls_pk_get_type(&pk) != MBEDTLS_PK_RSA ||
        (mbedtls_pk_get_bitlen(&pk) + 7) / 8 != expected_bytes ||
        sig_len != expected_bytes) {
        mbedtls_pk_free(&pk);
        return -1;
    }
    uint8_t digest[32];
    rc = mbedtls_sha256(msg, msg_len, digest, 0);
    if (rc == 0) {
        rc = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, sizeof(digest),
                               sig, sig_len);
    }
    wipe(digest, sizeof(digest));
    mbedtls_pk_free(&pk);
    return rc == 0 ? 0 : -1;
}

static int unwrap_oaep_sha256(const char *priv_pem, const uint8_t *env,
                              size_t env_len, uint8_t out[32])
{
    if (!priv_pem || !env || !out) {
        return -1;
    }
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = mbedtls_pk_parse_key(
        &pk, (const unsigned char *)priv_pem, strlen(priv_pem) + 1, NULL, 0,
        NULL, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "device key parse failed: -0x%04x", (unsigned)-rc);
        mbedtls_pk_free(&pk);
        return -1;
    }
    if (mbedtls_pk_get_type(&pk) != MBEDTLS_PK_RSA ||
        (mbedtls_pk_get_bitlen(&pk) + 7) / 8 != env_len) {
        ESP_LOGW(TAG, "device key/envelope mismatch: type=%d bits=%u env=%u",
                 (int)mbedtls_pk_get_type(&pk),
                 (unsigned)mbedtls_pk_get_bitlen(&pk), (unsigned)env_len);
        mbedtls_pk_free(&pk);
        return -1;
    }
    mbedtls_rsa_context *rsa = mbedtls_pk_rsa(pk);
    rc = mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21,
                                 MBEDTLS_MD_SHA256);
    if (rc == 0) {
        size_t olen = 0;
        uint8_t dek[512];
        if (env_len > sizeof(dek)) {
            rc = -1;
        } else {
            rc = mbedtls_pk_decrypt(&pk, env, env_len, dek, &olen, sizeof(dek),
                                    rng_adapter, NULL);
        }
        if (rc == 0 && olen == 32) {
            memcpy(out, dek, 32);
        } else {
            ESP_LOGW(TAG, "envelope unwrap failed: rc=-0x%04x olen=%u",
                     (unsigned)-rc, (unsigned)olen);
            rc = -1;
        }
        wipe(dek, sizeof(dek));
    } else {
        ESP_LOGW(TAG, "rsa padding failed: -0x%04x", (unsigned)-rc);
    }
    mbedtls_pk_free(&pk);
    return rc == 0 ? 0 : -1;
}

static int hkdf_sha256(const uint8_t *ikm, size_t ikm_len,
                       const uint8_t *salt, size_t salt_len,
                       const uint8_t *info, size_t info_len, uint8_t out[32])
{
    const mbedtls_md_info_t *md =
        mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md || !ikm || !out) {
        return -1;
    }
    return mbedtls_hkdf(md, salt, salt_len, ikm, ikm_len, info, info_len, out,
                        32) == 0
               ? 0
               : -1;
}

static int hmac_sha256(const uint8_t *key, size_t key_len,
                       const uint8_t *a, size_t a_len, const uint8_t *b,
                       size_t b_len, uint8_t out[32])
{
    const mbedtls_md_info_t *md =
        mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md || !key || !out) {
        return -1;
    }
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    RT_SEC_PROF_T0();
    int rc = mbedtls_md_setup(&ctx, md, 1);
    if (rc == 0) {
        rc = mbedtls_md_hmac_starts(&ctx, key, key_len);
    }
    RT_SEC_PROF_ADD(RT_SEC_PROF_HMAC_SETUP);
    RT_SEC_PROF_RESTART();
    if (rc == 0 && a_len) {
        rc = mbedtls_md_hmac_update(&ctx, a, a_len);
    }
    if (rc == 0 && b_len) {
        rc = mbedtls_md_hmac_update(&ctx, b, b_len);
    }
    RT_SEC_PROF_ADD(RT_SEC_PROF_HMAC_UPDATE);
    RT_SEC_PROF_RESTART();
    if (rc == 0) {
        rc = mbedtls_md_hmac_finish(&ctx, out);
    }
    RT_SEC_PROF_ADD(RT_SEC_PROF_HMAC_FINISH);
    RT_SEC_PROF_RESTART();
    mbedtls_md_free(&ctx);
    RT_SEC_PROF_ADD(RT_SEC_PROF_HMAC_FREE);
    return rc == 0 ? 0 : -1;
}

static int aes256_ctr(const uint8_t key[32], const uint8_t counter[16],
                      uint8_t *buf, size_t len)
{
    if (!key || !counter || (!buf && len)) {
        return -1;
    }
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    uint8_t nonce_counter[16];
    uint8_t stream_block[16];
    memcpy(nonce_counter, counter, sizeof(nonce_counter));
    memset(stream_block, 0, sizeof(stream_block));
    size_t nc_off = 0;
    RT_SEC_PROF_T0();
    int rc = mbedtls_aes_setkey_enc(&aes, key, 256);
    RT_SEC_PROF_ADD(RT_SEC_PROF_AES_SETUP);
    RT_SEC_PROF_RESTART();
    if (rc == 0) {
        rc = mbedtls_aes_crypt_ctr(&aes, len, &nc_off, nonce_counter,
                                   stream_block, buf, buf);
    }
    RT_SEC_PROF_ADD(RT_SEC_PROF_AES_PROCESS);
    RT_SEC_PROF_RESTART();
    wipe(nonce_counter, sizeof(nonce_counter));
    wipe(stream_block, sizeof(stream_block));
    mbedtls_aes_free(&aes);
    RT_SEC_PROF_ADD(RT_SEC_PROF_AES_FREE);
    return rc == 0 ? 0 : -1;
}

// ------------------------------------------------------ keyed fast path -----

typedef struct {
    mbedtls_sha256_context inner;  // state after absorbing K^ipad
    mbedtls_sha256_context outer;  // state after absorbing K^opad
    bool ready;
} hmac_keyed_t;

// Precompute the two keyed SHA-256 states once per entry. Every tile then
// clones them, so the ipad and opad blocks are hashed once instead of once
// per tile. The message is still hashed in full, and the outer hash still
// covers the inner digest, so the MAC is the standard HMAC value.
static int hmac_open(void **out, const uint8_t *key, size_t key_len)
{
    if (!out || (!key && key_len)) {
        return -1;
    }
    uint8_t k[64];
    uint8_t pad[64];
    memset(k, 0, sizeof(k));
    if (key_len > sizeof(k)) {
        mbedtls_sha256_context kh;
        mbedtls_sha256_init(&kh);
        int hrc = mbedtls_sha256_starts(&kh, 0);
        if (hrc == 0) {
            hrc = mbedtls_sha256_update(&kh, key, key_len);
        }
        if (hrc == 0) {
            hrc = mbedtls_sha256_finish(&kh, k);
        }
        mbedtls_sha256_free(&kh);
        if (hrc != 0) {
            wipe(k, sizeof(k));
            return -1;
        }
    } else if (key_len) {
        memcpy(k, key, key_len);
    }

    hmac_keyed_t *h = calloc(1, sizeof(*h));
    if (!h) {
        wipe(k, sizeof(k));
        return -1;
    }
    mbedtls_sha256_init(&h->inner);
    mbedtls_sha256_init(&h->outer);
    int rc = 0;
    for (size_t i = 0; i < sizeof(pad); i++) {
        pad[i] = (uint8_t)(k[i] ^ 0x36);
    }
    if (rc == 0) {
        rc = mbedtls_sha256_starts(&h->inner, 0);
    }
    if (rc == 0) {
        rc = mbedtls_sha256_update(&h->inner, pad, sizeof(pad));
    }
    for (size_t i = 0; i < sizeof(pad); i++) {
        pad[i] = (uint8_t)(k[i] ^ 0x5c);
    }
    if (rc == 0) {
        rc = mbedtls_sha256_starts(&h->outer, 0);
    }
    if (rc == 0) {
        rc = mbedtls_sha256_update(&h->outer, pad, sizeof(pad));
    }
    wipe(k, sizeof(k));
    wipe(pad, sizeof(pad));
    if (rc != 0) {
        mbedtls_sha256_free(&h->inner);
        mbedtls_sha256_free(&h->outer);
        wipe(h, sizeof(*h));
        free(h);
        return -1;
    }
    h->ready = true;
    *out = h;
    return 0;
}

// Standard HMAC over a || b. The clone is a plain context copy in every
// ESP-IDF SHA-256 backend, including the DMA and resume variants, because the
// context carries the full digest state after each call. mbedtls_md_clone is
// deliberately not used here: it copies the message-digest context but not the
// HMAC opad, so a finish on the clone would use the wrong outer pad.
static int hmac_verify(void *ctx, const uint8_t *a, size_t a_len,
                       const uint8_t *b, size_t b_len, uint8_t out[32])
{
    hmac_keyed_t *h = (hmac_keyed_t *)ctx;
    if (!h || !h->ready || !out) {
        return -1;
    }
    mbedtls_sha256_context t;
    mbedtls_sha256_context o;
    uint8_t inner_digest[32];
    RT_SEC_PROF_T0();
    mbedtls_sha256_clone(&t, &h->inner);
    RT_SEC_PROF_ADD(RT_SEC_PROF_HMAC_SETUP);
    RT_SEC_PROF_RESTART();
    int rc = 0;
    if (a_len) {
        rc = mbedtls_sha256_update(&t, a, a_len);
    }
    if (rc == 0 && b_len) {
        rc = mbedtls_sha256_update(&t, b, b_len);
    }
    RT_SEC_PROF_ADD(RT_SEC_PROF_HMAC_UPDATE);
    RT_SEC_PROF_RESTART();
    if (rc == 0) {
        rc = mbedtls_sha256_finish(&t, inner_digest);
    }
    if (rc == 0) {
        mbedtls_sha256_clone(&o, &h->outer);
        rc = mbedtls_sha256_update(&o, inner_digest,
                                   sizeof(inner_digest));
        if (rc == 0) {
            rc = mbedtls_sha256_finish(&o, out);
        }
    }
    RT_SEC_PROF_ADD(RT_SEC_PROF_HMAC_FINISH);
    wipe(&t, sizeof(t));
    wipe(&o, sizeof(o));
    wipe(inner_digest, sizeof(inner_digest));
    return rc == 0 ? 0 : -1;
}

static void hmac_close(void *ctx)
{
    hmac_keyed_t *h = (hmac_keyed_t *)ctx;
    if (!h) {
        return;
    }
    mbedtls_sha256_free(&h->inner);
    mbedtls_sha256_free(&h->outer);
    wipe(h, sizeof(*h));
    free(h);
}

typedef struct {
    mbedtls_aes_context aes;  // round keys for the package DEK
    bool ready;
} aes_keyed_t;

static int aes_open(void **out, const uint8_t key[32])
{
    if (!out || !key) {
        return -1;
    }
    aes_keyed_t *a = calloc(1, sizeof(*a));
    if (!a) {
        return -1;
    }
    mbedtls_aes_init(&a->aes);
    int rc = mbedtls_aes_setkey_enc(&a->aes, key, 256);
    if (rc != 0) {
        mbedtls_aes_free(&a->aes);
        wipe(a, sizeof(*a));
        free(a);
        return -1;
    }
    a->ready = true;
    *out = a;
    return 0;
}

// The context holds only the round keys. Every call still starts from the
// tile's counter with a zeroed stream block, so the keystream is unchanged.
static int aes_ctr_ctx(void *ctx, const uint8_t counter[16], uint8_t *buf,
                       size_t len)
{
    aes_keyed_t *a = (aes_keyed_t *)ctx;
    if (!a || !a->ready || !counter || (!buf && len)) {
        return -1;
    }
    uint8_t nonce_counter[16];
    uint8_t stream_block[16];
    RT_SEC_PROF_T0();
    memcpy(nonce_counter, counter, sizeof(nonce_counter));
    memset(stream_block, 0, sizeof(stream_block));
    size_t nc_off = 0;
    RT_SEC_PROF_ADD(RT_SEC_PROF_AES_SETUP);
    RT_SEC_PROF_RESTART();
    int rc = mbedtls_aes_crypt_ctr(&a->aes, len, &nc_off, nonce_counter,
                                   stream_block, buf, buf);
    RT_SEC_PROF_ADD(RT_SEC_PROF_AES_PROCESS);
    RT_SEC_PROF_RESTART();
    wipe(nonce_counter, sizeof(nonce_counter));
    wipe(stream_block, sizeof(stream_block));
    RT_SEC_PROF_ADD(RT_SEC_PROF_AES_FREE);
    return rc == 0 ? 0 : -1;
}

static void aes_close(void *ctx)
{
    aes_keyed_t *a = (aes_keyed_t *)ctx;
    if (!a) {
        return;
    }
    mbedtls_aes_free(&a->aes);
    wipe(a, sizeof(*a));
    free(a);
}

const rt_sec_crypto_ops_t rt_sec_crypto_mbedtls = {
    .verify_pkcs1_sha256 = verify_pkcs1_sha256,
    .unwrap_oaep_sha256 = unwrap_oaep_sha256,
    .hkdf_sha256 = hkdf_sha256,
    .hmac_sha256 = hmac_sha256,
    .aes256_ctr = aes256_ctr,
    .hmac_open = hmac_open,
    .hmac_verify = hmac_verify,
    .hmac_close = hmac_close,
    .aes_open = aes_open,
    .aes_ctr_ctx = aes_ctr_ctx,
    .aes_close = aes_close,
};
