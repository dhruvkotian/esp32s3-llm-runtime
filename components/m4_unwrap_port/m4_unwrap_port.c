// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 D_UNWRAP device port.
//
// The record layout, the AAD and the erased-tail rule live in the pure
// m4_unwrap.c core. This file only supplies the three operations the core
// asks for: AES-256-GCM seal, AES-256-GCM open and random bytes. K_wrap is a
// separate call so the caller decides when the HMAC peripheral is touched.
//
// No eFuse field is read or written here. The HMAC peripheral uses the
// protected D_ROOT block internally and returns only the derived K_wrap.

#include "m4_unwrap_port.h"

#if !defined(ESP_PLATFORM)
#error "m4_unwrap_port.c is an ESP-IDF only source"
#endif

#include <stddef.h>
#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_hmac.h"
#include "esp_random.h"

#include "mbedtls/cipher.h"
#include "mbedtls/gcm.h"

_Static_assert(M4_UNWRAP_PORT_KEY_BYTES == 32u,
               "AES-256-GCM needs a 32-byte key");
_Static_assert(M4_UNWRAP_PORT_KWRAP_DOMAIN_BYTES + 1u ==
                   sizeof(M4_UNWRAP_PORT_KWRAP_DOMAIN),
               "the K_wrap domain length must match the string literal");
_Static_assert(M4_UNWRAP_PORT_HMAC_KEY == HMAC_KEY2,
               "the K_wrap key id must match the D_ROOT eFuse block");

static bool valid_aead_args(const uint8_t key[32],
                            const uint8_t nonce[M4_UNWRAP_NONCE_BYTES],
                            const uint8_t *aad, size_t aad_len,
                            const uint8_t *input, size_t input_len,
                            const uint8_t *output, const uint8_t *tag)
{
    if (key == NULL || nonce == NULL || tag == NULL) {
        return false;
    }
    if (aad_len > 0u && aad == NULL) {
        return false;
    }
    if (input_len > M4_UNWRAP_MAX_CIPHERTEXT) {
        return false;
    }
    if (input_len > 0u && (input == NULL || output == NULL)) {
        return false;
    }
    return true;
}

static bool port_seal(void *ctx, const uint8_t key[32],
                      const uint8_t nonce[M4_UNWRAP_NONCE_BYTES],
                      const uint8_t *aad, size_t aad_len,
                      const uint8_t *plain, size_t plain_len,
                      uint8_t *cipher, uint8_t tag[M4_UNWRAP_TAG_BYTES])
{
    (void)ctx;
    if (!valid_aead_args(key, nonce, aad, aad_len, plain, plain_len,
                         cipher, tag)) {
        return false;
    }

    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key,
                                M4_UNWRAP_PORT_KEY_BYTES * 8u);
    if (rc == 0) {
        rc = mbedtls_gcm_crypt_and_tag(
            &gcm, MBEDTLS_GCM_ENCRYPT, plain_len, nonce,
            M4_UNWRAP_NONCE_BYTES, aad, aad_len, plain, cipher,
            M4_UNWRAP_TAG_BYTES, tag);
    }
    mbedtls_gcm_free(&gcm);

    if (rc != 0 && plain_len > 0u) {
        memset(cipher, 0, plain_len);
        memset(tag, 0, M4_UNWRAP_TAG_BYTES);
    }
    return rc == 0;
}

static bool port_open(void *ctx, const uint8_t key[32],
                      const uint8_t nonce[M4_UNWRAP_NONCE_BYTES],
                      const uint8_t *aad, size_t aad_len,
                      const uint8_t *cipher, size_t cipher_len,
                      const uint8_t tag[M4_UNWRAP_TAG_BYTES],
                      uint8_t *plain)
{
    (void)ctx;
    if (!valid_aead_args(key, nonce, aad, aad_len, cipher, cipher_len,
                         plain, tag)) {
        return false;
    }

    // mbedTLS decrypts before it checks the tag. Decrypt into scratch and copy
    // only after the tag verifies, so a bad record never writes plaintext to
    // the caller's buffer.
    size_t scratch_len = cipher_len > 0u ? cipher_len : 1u;
    uint8_t *scratch = heap_caps_malloc(scratch_len, MALLOC_CAP_8BIT);
    if (scratch == NULL) {
        return false;
    }

    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key,
                                M4_UNWRAP_PORT_KEY_BYTES * 8u);
    if (rc == 0) {
        rc = mbedtls_gcm_auth_decrypt(
            &gcm, cipher_len, nonce, M4_UNWRAP_NONCE_BYTES, aad, aad_len,
            tag, M4_UNWRAP_TAG_BYTES, cipher, scratch);
    }
    mbedtls_gcm_free(&gcm);

    if (rc == 0) {
        if (cipher_len > 0u) {
            memcpy(plain, scratch, cipher_len);
        }
    } else if (cipher_len > 0u) {
        memset(plain, 0, cipher_len);
    }
    m4_unwrap_port_zeroise(scratch, scratch_len);
    heap_caps_free(scratch);
    return rc == 0;
}

static bool port_random(void *ctx, uint8_t *out, size_t len)
{
    (void)ctx;
    if (out == NULL || len == 0u) {
        return false;
    }
    esp_fill_random(out, len);
    return true;
}

const m4_unwrap_aead_t *m4_unwrap_port_aead(void)
{
    static const m4_unwrap_aead_t aead = {
        .ctx = NULL,
        .seal = port_seal,
        .open = port_open,
        .random = port_random,
    };
    return &aead;
}

bool m4_unwrap_port_kwrap(uint8_t out[M4_UNWRAP_PORT_KEY_BYTES])
{
    if (out == NULL) {
        return false;
    }
    esp_err_t rc = esp_hmac_calculate(
        (hmac_key_id_t)M4_UNWRAP_PORT_HMAC_KEY,
        (const uint8_t *)M4_UNWRAP_PORT_KWRAP_DOMAIN,
        (int)M4_UNWRAP_PORT_KWRAP_DOMAIN_BYTES, out);
    if (rc != ESP_OK) {
        m4_unwrap_port_zeroise(out, M4_UNWRAP_PORT_KEY_BYTES);
        return false;
    }
    return true;
}

void m4_unwrap_port_zeroise(void *buffer, size_t len)
{
    if (buffer == NULL || len == 0u) {
        return;
    }
    volatile uint8_t *p = (volatile uint8_t *)buffer;
    while (len > 0u) {
        *p++ = 0u;
        len--;
    }
}
