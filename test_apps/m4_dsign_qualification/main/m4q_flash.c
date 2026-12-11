// SPDX-License-Identifier: GPL-3.0-only
// m4ds and m4keys partition access for the qualification app.

#include "m4q_flash.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_hmac.h"
#include "esp_partition.h"
#include "esp_random.h"

#include "mbedtls/gcm.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"

#include "m4_dsign.h"
#include "m4_dsign_partition.h"
#include "m4_unwrap.h"

#include "m4q_crypto.h"
#include "m4q_test_key.h"

static char s_error[96];

static int esp_rng(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    esp_fill_random(out, len);
    return 0;
}

static void set_error(const char *text)
{
    snprintf(s_error, sizeof(s_error), "%s", text);
}

const char *m4q_flash_partition_error(void)
{
    return s_error;
}

static const esp_partition_t *find_checked(const char *label)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_UNDEFINED, label);
    if (part == NULL) {
        set_error("partition not found");
        return NULL;
    }
    if (strcmp(part->label, label) != 0 || part->type != ESP_PARTITION_TYPE_DATA ||
        part->subtype != ESP_PARTITION_SUBTYPE_DATA_UNDEFINED ||
        part->size != M4Q_PARTITION_BYTES || part->readonly) {
        set_error("partition identity is wrong");
        return NULL;
    }
    // esp_partition_t.encrypted is forced false while flash encryption is
    // disabled, even when the table carries the encrypted flag. That is the
    // intended blocker, and the message says so rather than blaming the table.
    if (!part->encrypted) {
        set_error("partition exists but flash encryption is not enabled");
        return NULL;
    }
    return part;
}

const void *m4q_flash_m4ds(void)
{
    const esp_partition_t *part =
        find_checked(M4_DSIGN_PARTITION_LABEL);
    if (part != NULL && !m4_dsign_partition_identity_ok(
                             part->label, (uint32_t)part->type,
                             (uint32_t)part->subtype, part->size,
                             part->encrypted, part->readonly)) {
        set_error("m4ds identity is wrong");
        return NULL;
    }
    return part;
}

const void *m4q_flash_m4keys(void)
{
    return find_checked(M4Q_UNWRAP_PARTITION_LABEL);
}

static bool tail_erased(const esp_partition_t *part, size_t from)
{
    uint8_t *tail = (uint8_t *)heap_caps_malloc(
        part->size - from, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    bool ok = false;

    if (tail == NULL) {
        set_error("no heap for the m4ds tail");
        return false;
    }
    // A physical read, not a decrypted read: encrypted erased flash reads as
    // pseudorandom plaintext through esp_partition_read().
    if (esp_partition_read_raw(part, from, tail, part->size - from) != ESP_OK) {
        set_error("m4ds raw tail read failed");
        goto out;
    }
    for (size_t i = 0; i < part->size - from; i++) {
        if (tail[i] != 0xffu) {
            set_error("m4ds tail is not physically erased");
            goto out;
        }
    }
    ok = true;

out:
    heap_caps_free(tail);
    return ok;
}

bool m4q_flash_write_ds(const uint8_t record[M4Q_DS_RECORD_BYTES])
{
    const esp_partition_t *part;
    uint8_t stored[M4Q_DS_STORED_BYTES];
    uint8_t readback[M4Q_DS_STORED_BYTES];

    if (record == NULL) {
        return false;
    }
    part = (const esp_partition_t *)m4q_flash_m4ds();
    if (part == NULL) {
        return false;
    }
    memset(stored, 0, sizeof(stored));
    memcpy(stored, record, M4Q_DS_RECORD_BYTES);

    if (esp_partition_erase_range(part, 0, M4Q_PARTITION_BYTES) != ESP_OK) {
        set_error("m4ds erase failed");
        return false;
    }
    if (esp_partition_write(part, 0, stored, sizeof(stored)) != ESP_OK) {
        set_error("m4ds write failed");
        return false;
    }
    if (esp_partition_read(part, 0, readback, sizeof(readback)) != ESP_OK) {
        set_error("m4ds readback failed");
        return false;
    }
    if (memcmp(readback, stored, sizeof(stored)) != 0) {
        set_error("m4ds readback differs");
        return false;
    }
    if (!tail_erased(part, M4Q_DS_STORED_BYTES)) {
        return false;
    }
    return true;
}

bool m4q_flash_read_ds(uint8_t record[M4Q_DS_RECORD_BYTES],
                       uint8_t stored[M4Q_DS_STORED_BYTES])
{
    const esp_partition_t *part;
    uint8_t *tail;
    const char *why = NULL;
    bool ok = false;

    if (record == NULL || stored == NULL) {
        return false;
    }
    part = (const esp_partition_t *)m4q_flash_m4ds();
    if (part == NULL) {
        return false;
    }
    if (esp_partition_read(part, 0, stored, M4Q_DS_STORED_BYTES) != ESP_OK) {
        set_error("m4ds read failed");
        return false;
    }
    tail = (uint8_t *)heap_caps_malloc(
        M4Q_PARTITION_BYTES - M4Q_DS_STORED_BYTES,
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (tail == NULL) {
        set_error("no heap for the m4ds tail");
        return false;
    }
    if (esp_partition_read_raw(part, M4Q_DS_STORED_BYTES, tail,
                               M4Q_PARTITION_BYTES - M4Q_DS_STORED_BYTES) !=
        ESP_OK) {
        set_error("m4ds raw tail read failed");
        goto out;
    }
    if (!m4_ds_validate(stored, M4Q_DS_STORED_BYTES, M4Q_DS_RECORD_BYTES,
                        M4Q_PARTITION_BYTES, tail,
                        M4Q_PARTITION_BYTES - M4Q_DS_STORED_BYTES, &why)) {
        set_error(why != NULL ? why : "m4ds layout is invalid");
        goto out;
    }
    memcpy(record, stored, M4Q_DS_RECORD_BYTES);
    ok = true;

out:
    heap_caps_free(tail);
    return ok;
}

bool m4q_flash_erase_ds(void)
{
    const esp_partition_t *part =
        (const esp_partition_t *)m4q_flash_m4ds();
    if (part == NULL) {
        return false;
    }
    if (esp_partition_erase_range(part, 0, M4Q_PARTITION_BYTES) != ESP_OK) {
        set_error("m4ds erase failed");
        return false;
    }
    return tail_erased(part, 0);
}

// ------------------------------------------------------------- D_UNWRAP -----

typedef struct {
    mbedtls_gcm_context gcm;
    bool ready;
} gcm_backend_t;

static bool gcm_begin(gcm_backend_t *b, const uint8_t key[32])
{
    if (b == NULL || key == NULL) {
        return false;
    }
    mbedtls_gcm_init(&b->gcm);
    b->ready = mbedtls_gcm_setkey(&b->gcm, MBEDTLS_CIPHER_ID_AES, key, 256) == 0;
    return b->ready;
}

static void gcm_end(gcm_backend_t *b)
{
    if (b != NULL) {
        mbedtls_gcm_free(&b->gcm);
        b->ready = false;
    }
}

static bool gcm_seal(void *ctx, const uint8_t key[32],
                     const uint8_t nonce[M4_UNWRAP_NONCE_BYTES],
                     const uint8_t *aad, size_t aad_len, const uint8_t *plain,
                     size_t plain_len, uint8_t *cipher,
                     uint8_t tag[M4_UNWRAP_TAG_BYTES])
{
    gcm_backend_t b;
    bool ok = false;

    (void)ctx;
    if (!gcm_begin(&b, key)) {
        return false;
    }
    ok = mbedtls_gcm_crypt_and_tag(&b.gcm, MBEDTLS_GCM_ENCRYPT, plain_len,
                                   nonce, M4_UNWRAP_NONCE_BYTES, aad, aad_len,
                                   plain, cipher, M4_UNWRAP_TAG_BYTES,
                                   tag) == 0;
    gcm_end(&b);
    return ok;
}

static bool gcm_open(void *ctx, const uint8_t key[32],
                     const uint8_t nonce[M4_UNWRAP_NONCE_BYTES],
                     const uint8_t *aad, size_t aad_len, const uint8_t *cipher,
                     size_t cipher_len,
                     const uint8_t tag[M4_UNWRAP_TAG_BYTES], uint8_t *plain)
{
    gcm_backend_t b;
    bool ok = false;

    (void)ctx;
    if (!gcm_begin(&b, key)) {
        return false;
    }
    ok = mbedtls_gcm_auth_decrypt(&b.gcm, cipher_len, nonce,
                                  M4_UNWRAP_NONCE_BYTES, aad, aad_len, tag,
                                  M4_UNWRAP_TAG_BYTES, cipher, plain) == 0;
    gcm_end(&b);
    return ok;
}

static bool gcm_random(void *ctx, uint8_t *out, size_t len)
{
    (void)ctx;
    m4q_random(out, len);
    return true;
}

bool m4q_flash_seal_unwrap(void)
{
    const esp_partition_t *part =
        (const esp_partition_t *)m4q_flash_m4keys();
    mbedtls_pk_context pk;
    mbedtls_rsa_context *rsa;
    m4_unwrap_aead_t aead;
    m4_unwrap_seal_state_t state;
    m4_unwrap_header_t header;
    uint8_t *der = NULL;
    uint8_t *stored = NULL;
    uint8_t *readback = NULL;
    uint8_t *plain = NULL;
    uint8_t *tail = NULL;
    uint8_t kwrap[32];
    size_t stored_len = 0;
    size_t plain_len = 0;
    bool ok = false;

    if (part == NULL) {
        return false;
    }
    mbedtls_pk_init(&pk);
    m4q_wipe(kwrap, sizeof(kwrap));
    der = (uint8_t *)heap_caps_malloc(2400, MALLOC_CAP_INTERNAL |
                                                 MALLOC_CAP_8BIT);
    stored = (uint8_t *)heap_caps_calloc(1, M4Q_PARTITION_BYTES,
                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    readback = (uint8_t *)heap_caps_malloc(M4Q_PARTITION_BYTES,
                                           MALLOC_CAP_INTERNAL |
                                               MALLOC_CAP_8BIT);
    plain = (uint8_t *)heap_caps_malloc(M4_UNWRAP_MAX_CIPHERTEXT,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (der == NULL || stored == NULL || readback == NULL || plain == NULL) {
        set_error("no heap for the D_UNWRAP seal");
        goto out;
    }

    if (mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0) {
        set_error("cannot create the D_UNWRAP key context");
        goto out;
    }
    rsa = mbedtls_pk_rsa(pk);
    if (mbedtls_rsa_gen_key(rsa, esp_rng, NULL, 3072, 65537) != 0) {
        set_error("D_UNWRAP key generation failed");
        goto out;
    }
    int der_len = mbedtls_pk_write_key_der(&pk, der, 2400);
    if (der_len <= 0 || (size_t)der_len > M4_UNWRAP_MAX_CIPHERTEXT) {
        set_error("PKCS#8 export failed");
        goto out;
    }
    const uint8_t *der_start = der + 2400 - (size_t)der_len;

    if (esp_hmac_calculate(HMAC_KEY2, (const uint8_t *)M4Q_LABEL_UNWRAP,
                           M4Q_LABEL_UNWRAP_LEN, kwrap) != ESP_OK) {
        set_error("K_wrap derivation failed");
        goto out;
    }

    memset(&aead, 0, sizeof(aead));
    aead.ctx = NULL;
    aead.seal = gcm_seal;
    aead.open = gcm_open;
    aead.random = gcm_random;
    m4_unwrap_seal_state_init(&state);
    if (!m4_unwrap_seal(&aead, kwrap, &state, der_start, (size_t)der_len,
                        stored, M4Q_PARTITION_BYTES, &stored_len, &header)) {
        set_error("D_UNWRAP seal failed");
        goto out;
    }
    if (esp_partition_erase_range(part, 0, M4Q_PARTITION_BYTES) != ESP_OK ||
        esp_partition_write(part, 0, stored, stored_len) != ESP_OK ||
        esp_partition_read(part, 0, readback, stored_len) != ESP_OK) {
        set_error("m4keys write or readback failed");
        goto out;
    }
    if (memcmp(stored, readback, stored_len) != 0) {
        set_error("m4keys readback differs");
        goto out;
    }
    tail = (uint8_t *)heap_caps_malloc(M4Q_PARTITION_BYTES - stored_len,
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (tail == NULL ||
        esp_partition_read_raw(part, stored_len, tail,
                               M4Q_PARTITION_BYTES - stored_len) != ESP_OK) {
        set_error("m4keys raw tail read failed");
        goto out;
    }
    if (!m4_unwrap_open(&aead, kwrap, readback, stored_len,
                        M4Q_PARTITION_BYTES, tail,
                        M4Q_PARTITION_BYTES - stored_len, plain,
                        M4_UNWRAP_MAX_CIPHERTEXT, &plain_len, &header) ||
        plain_len != (size_t)der_len ||
        memcmp(plain, der_start, plain_len) != 0) {
        set_error("D_UNWRAP readback did not unseal");
        goto out;
    }
    ok = true;

out:
    mbedtls_pk_free(&pk);
    m4q_wipe(kwrap, sizeof(kwrap));
    if (der != NULL) {
        m4q_wipe(der, 2400);
        heap_caps_free(der);
    }
    if (stored != NULL) {
        m4q_wipe(stored, M4Q_PARTITION_BYTES);
        heap_caps_free(stored);
    }
    if (readback != NULL) {
        m4q_wipe(readback, M4Q_PARTITION_BYTES);
        heap_caps_free(readback);
    }
    if (plain != NULL) {
        m4q_wipe(plain, M4_UNWRAP_MAX_CIPHERTEXT);
        heap_caps_free(plain);
    }
    if (tail != NULL) {
        heap_caps_free(tail);
    }
    return ok;
}
