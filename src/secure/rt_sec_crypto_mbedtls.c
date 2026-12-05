// SPDX-License-Identifier: GPL-3.0-only
// mbedTLS backend for the confidential loader.
//
// This file is compiled only by the ESP-IDF component. The host harness uses
// its own deterministic backend, so the host build gains no mbedTLS
// dependency and the device path stays the only one that touches keys.

#include "secure/rt_sec_crypto.h"

#include <string.h>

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
    int rc = mbedtls_md_setup(&ctx, md, 1);
    if (rc == 0) {
        rc = mbedtls_md_hmac_starts(&ctx, key, key_len);
    }
    if (rc == 0 && a_len) {
        rc = mbedtls_md_hmac_update(&ctx, a, a_len);
    }
    if (rc == 0 && b_len) {
        rc = mbedtls_md_hmac_update(&ctx, b, b_len);
    }
    if (rc == 0) {
        rc = mbedtls_md_hmac_finish(&ctx, out);
    }
    mbedtls_md_free(&ctx);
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
    int rc = mbedtls_aes_setkey_enc(&aes, key, 256);
    if (rc == 0) {
        uint8_t nonce_counter[16];
        uint8_t stream_block[16];
        memcpy(nonce_counter, counter, sizeof(nonce_counter));
        memset(stream_block, 0, sizeof(stream_block));
        size_t nc_off = 0;
        rc = mbedtls_aes_crypt_ctr(&aes, len, &nc_off, nonce_counter,
                                   stream_block, buf, buf);
        wipe(nonce_counter, sizeof(nonce_counter));
        wipe(stream_block, sizeof(stream_block));
    }
    mbedtls_aes_free(&aes);
    return rc == 0 ? 0 : -1;
}

const rt_sec_crypto_ops_t rt_sec_crypto_mbedtls = {
    .verify_pkcs1_sha256 = verify_pkcs1_sha256,
    .unwrap_oaep_sha256 = unwrap_oaep_sha256,
    .hkdf_sha256 = hkdf_sha256,
    .hmac_sha256 = hmac_sha256,
    .aes256_ctr = aes256_ctr,
};
