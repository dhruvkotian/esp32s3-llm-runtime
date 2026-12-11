// SPDX-License-Identifier: GPL-3.0-only
// RSA-3072, DS parameter and evidence helpers for the qualification app.

#include "m4q_crypto.h"

#include <stddef.h>
#include <string.h>

#include "esp_ds.h"
#include "esp_heap_caps.h"
#include "esp_random.h"

#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/sha256.h"

#include "m4_dsign.h"

#define M4Q_RSA_BYTES 384u

// The app stores and copies esp_ds_data_t verbatim, and copies the core's
// plaintext parameter struct straight into esp_ds_p_data_t. Both assumptions
// are load-bearing, so they are checked at compile time here as well as in the
// frozen adapter.
_Static_assert(sizeof(esp_ds_data_t) == M4_DSIGN_DS_RECORD_BYTES,
               "the encrypted DS record must be the m4ds record size");
_Static_assert(sizeof(m4_ds_params_t) == sizeof(esp_ds_p_data_t),
               "the plaintext parameter structs must have the same size");
_Static_assert(offsetof(m4_ds_params_t, m_prime) ==
                   offsetof(esp_ds_p_data_t, M_prime),
               "M_prime offset must match");
_Static_assert(offsetof(m4_ds_params_t, length) ==
                   offsetof(esp_ds_p_data_t, length),
               "length offset must match");

struct m4q_key {
    mbedtls_rsa_context rsa;
};

static int esp_rng(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    esp_fill_random(out, len);
    return 0;
}

void m4q_wipe(void *buffer, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)buffer;
    while (len-- > 0u) {
        *p++ = 0;
    }
}

m4q_key_t *m4q_key_generate(void)
{
    m4q_key_t *key = (m4q_key_t *)heap_caps_calloc(
        1, sizeof(*key), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (key == NULL) {
        return NULL;
    }
    mbedtls_rsa_init(&key->rsa);
    if (mbedtls_rsa_set_padding(&key->rsa, MBEDTLS_RSA_PKCS_V15,
                                MBEDTLS_MD_NONE) != 0 ||
        mbedtls_rsa_gen_key(&key->rsa, esp_rng, NULL, 3072, 65537) != 0) {
        mbedtls_rsa_free(&key->rsa);
        m4q_wipe(key, sizeof(*key));
        heap_caps_free(key);
        return NULL;
    }
    return key;
}

void m4q_key_free(m4q_key_t *key)
{
    if (key == NULL) {
        return;
    }
    mbedtls_rsa_free(&key->rsa);
    m4q_wipe(key, sizeof(*key));
    heap_caps_free(key);
}

bool m4q_key_build_params(const m4q_key_t *key, m4_ds_params_t *params)
{
    mbedtls_mpi n;
    mbedtls_mpi p;
    mbedtls_mpi q;
    mbedtls_mpi d;
    mbedtls_mpi e;
    uint8_t n_be[M4Q_RSA_BYTES];
    uint8_t d_be[M4Q_RSA_BYTES];
    bool ok = false;

    if (key == NULL || params == NULL) {
        return false;
    }
    mbedtls_mpi_init(&n);
    mbedtls_mpi_init(&p);
    mbedtls_mpi_init(&q);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&e);

    if (mbedtls_rsa_export(&key->rsa, &n, &p, &q, &d, &e) != 0) {
        goto out;
    }
    if (mbedtls_mpi_bitlen(&n) != 3072u) {
        goto out;
    }
    if (mbedtls_mpi_write_binary(&n, n_be, sizeof(n_be)) != 0) {
        goto out;
    }
    size_t d_len = mbedtls_mpi_size(&d);
    if (d_len == 0u || d_len > sizeof(d_be)) {
        goto out;
    }
    if (mbedtls_mpi_write_binary(&d, d_be, d_len) != 0) {
        goto out;
    }
    ok = m4_ds_params_from_rsa(n_be, sizeof(n_be), d_be, d_len, 3072u,
                               M4_DS_PARAMS_MAX_BITS, params) ==
         M4_DS_PARAMS_OK;

out:
    mbedtls_mpi_free(&n);
    mbedtls_mpi_free(&p);
    mbedtls_mpi_free(&q);
    mbedtls_mpi_free(&d);
    mbedtls_mpi_free(&e);
    m4q_wipe(n_be, sizeof(n_be));
    m4q_wipe(d_be, sizeof(d_be));
    return ok;
}

static const char base64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64_encode(const uint8_t *in, size_t len, uint8_t *out)
{
    size_t written = 0;
    size_t i = 0;

    while (i + 3u <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1u] << 8) |
                     in[i + 2u];
        out[written++] = (uint8_t)base64_table[(v >> 18) & 0x3fu];
        out[written++] = (uint8_t)base64_table[(v >> 12) & 0x3fu];
        out[written++] = (uint8_t)base64_table[(v >> 6) & 0x3fu];
        out[written++] = (uint8_t)base64_table[v & 0x3fu];
        i += 3u;
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1u < len) {
            v |= (uint32_t)in[i + 1u] << 8;
        }
        out[written++] = (uint8_t)base64_table[(v >> 18) & 0x3fu];
        out[written++] = (uint8_t)base64_table[(v >> 12) & 0x3fu];
        out[written++] = (i + 1u < len)
                             ? (uint8_t)base64_table[(v >> 6) & 0x3fu]
                             : (uint8_t)'=';
        out[written++] = (uint8_t)'=';
    }
    return written;
}

bool m4q_key_public_pem(const m4q_key_t *key, uint8_t *out, size_t cap,
                        size_t *len)
{
    static const char header[] = "-----BEGIN PUBLIC KEY-----\n";
    static const char footer[] = "-----END PUBLIC KEY-----\n";
    mbedtls_pk_context pk;
    uint8_t der[512];
    uint8_t b64[700];
    size_t written = 0;

    if (key == NULL || out == NULL || len == NULL) {
        return false;
    }
    mbedtls_pk_init(&pk);
    if (mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
        mbedtls_rsa_copy(mbedtls_pk_rsa(pk), &key->rsa) != 0) {
        mbedtls_pk_free(&pk);
        return false;
    }
    int der_written = mbedtls_pk_write_pubkey_der(&pk, der, sizeof(der));
    mbedtls_pk_free(&pk);
    if (der_written <= 0 || (size_t)der_written > sizeof(der)) {
        return false;
    }
    size_t der_len = (size_t)der_written;
    const uint8_t *der_start = der + sizeof(der) - der_len;
    size_t b64_len = base64_encode(der_start, der_len, b64);

    if (sizeof(header) - 1u + b64_len + (b64_len / 64u) + 1u +
            sizeof(footer) - 1u + 1u >
        cap) {
        return false;
    }
    memcpy(out + written, header, sizeof(header) - 1u);
    written += sizeof(header) - 1u;
    for (size_t i = 0; i < b64_len; i += 64u) {
        size_t chunk = b64_len - i;
        if (chunk > 64u) {
            chunk = 64u;
        }
        memcpy(out + written, b64 + i, chunk);
        written += chunk;
        out[written++] = '\n';
    }
    memcpy(out + written, footer, sizeof(footer) - 1u);
    written += sizeof(footer) - 1u;
    out[written] = '\0';
    *len = written;
    m4q_wipe(der, sizeof(der));
    m4q_wipe(b64, sizeof(b64));
    return true;
}

bool m4q_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    return out != NULL && mbedtls_sha256(data, len, out, 0) == 0;
}

bool m4q_encrypt_params(const m4_ds_params_t *params,
                        const uint8_t hmac_key[32], const uint8_t iv[16],
                        uint8_t record[1604])
{
    esp_ds_p_data_t *plain;
    esp_ds_data_t *data;
    bool ok = false;

    if (params == NULL || hmac_key == NULL || iv == NULL || record == NULL) {
        return false;
    }
    plain = (esp_ds_p_data_t *)heap_caps_calloc(
        1, sizeof(*plain), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    data = (esp_ds_data_t *)heap_caps_calloc(
        1, sizeof(*data), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (plain == NULL || data == NULL) {
        goto out;
    }
    memcpy(plain, params, sizeof(*plain));
    if (esp_ds_encrypt_params(data, iv, plain, hmac_key) != ESP_OK) {
        goto out;
    }
    memcpy(record, data, sizeof(*data));
    ok = true;

out:
    if (plain != NULL) {
        m4q_wipe(plain, sizeof(*plain));
        heap_caps_free(plain);
    }
    if (data != NULL) {
        m4q_wipe(data, sizeof(*data));
        heap_caps_free(data);
    }
    return ok;
}

bool m4q_ds_sign(const uint8_t record[1604], const uint8_t message[384],
                 uint8_t signature[384])
{
    esp_ds_data_t *data;
    bool ok = false;

    if (record == NULL || message == NULL || signature == NULL) {
        return false;
    }
    data = (esp_ds_data_t *)heap_caps_aligned_alloc(
        4, sizeof(*data), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (data == NULL) {
        return false;
    }
    memcpy(data, record, sizeof(*data));
    if (esp_ds_sign(message, data, HMAC_KEY3, signature) == ESP_OK) {
        ok = true;
    }
    m4q_wipe(data, sizeof(*data));
    heap_caps_free(data);
    return ok;
}

bool m4q_verify_pem(const uint8_t *pem, size_t pem_len,
                    const uint8_t digest[32], const uint8_t signature[384])
{
    mbedtls_pk_context pk;
    uint8_t sig_be[M4Q_RSA_BYTES];
    bool ok = false;

    if (pem == NULL || pem_len == 0u || digest == NULL || signature == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(sig_be); i++) {
        sig_be[i] = signature[sizeof(sig_be) - 1u - i];
    }
    mbedtls_pk_init(&pk);
    // The stored PEM carries a terminating NUL, matching the frozen adapter.
    if (mbedtls_pk_parse_public_key(&pk, pem, pem_len + 1u) == 0 &&
        mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 32, sig_be,
                          sizeof(sig_be)) == 0) {
        ok = true;
    }
    mbedtls_pk_free(&pk);
    m4q_wipe(sig_be, sizeof(sig_be));
    return ok;
}

void m4q_random(uint8_t *out, size_t len)
{
    if (out != NULL && len > 0u) {
        esp_fill_random(out, len);
    }
}

bool m4q_self_test_digest(const uint8_t mac[6], const uint8_t attempt_id[32],
                          uint8_t out[32])
{
    mbedtls_sha256_context ctx;
    bool ok = false;

    if (mac == NULL || attempt_id == NULL || out == NULL) {
        return false;
    }
    mbedtls_sha256_init(&ctx);
    if (mbedtls_sha256_starts(&ctx, 0) == 0 &&
        mbedtls_sha256_update(&ctx,
                              (const uint8_t *)M4_DSIGN_SELFTEST_LABEL,
                              M4_DSIGN_SELFTEST_LABEL_BYTES) == 0 &&
        mbedtls_sha256_update(&ctx, mac, 6) == 0 &&
        mbedtls_sha256_update(&ctx, attempt_id, 32) == 0 &&
        mbedtls_sha256_finish(&ctx, out) == 0) {
        ok = true;
    }
    mbedtls_sha256_free(&ctx);
    return ok;
}
