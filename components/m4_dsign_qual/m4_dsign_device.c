// SPDX-License-Identifier: GPL-3.0-only
// Qualification-only ESP32-S3 device adapter for the D_SIGN sequence.
//
// The state machine, durable order and section 13.6 decisions are in the pure
// core. This file only maps the core's operations table onto ESP-IDF. It has
// no sequence of its own.

#include "m4_dsign_device.h"

#if !defined(ESP_PLATFORM)
#error "m4_dsign_device.c is an ESP-IDF only source"
#endif

#include "soc/soc_caps.h"

#if !defined(SOC_DIG_SIGN_SUPPORTED) || !SOC_DIG_SIGN_SUPPORTED
#error "the D_SIGN adapter requires a target with the DS peripheral"
#endif

#include <stddef.h>
#include <string.h>

#include "bootloader_random.h"

#include "esp_ds.h"
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_heap_caps.h"
#include "esp_hmac.h"
#include "esp_memory_utils.h"
#include "esp_random.h"

#include "mbedtls/bignum.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/sha256.h"

#include "m4_ds_params.h"
#include "m4_dsign_partition.h"

_Static_assert(M4_DSIGN_PARTITION_BYTES == M4_DSIGN_DS_PARTITION_BYTES,
               "the partition identity must match the DS record contract");

// The adapter copies the plaintext params into esp_ds_p_data_t directly. The
// layouts are part of the contract, so a mismatch is a compile error.
_Static_assert(sizeof(m4_ds_params_t) == sizeof(esp_ds_p_data_t),
               "m4_ds_params_t must match esp_ds_p_data_t");
_Static_assert(offsetof(m4_ds_params_t, y) == offsetof(esp_ds_p_data_t, Y),
               "Y offset must match");
_Static_assert(offsetof(m4_ds_params_t, m) == offsetof(esp_ds_p_data_t, M),
               "M offset must match");
_Static_assert(offsetof(m4_ds_params_t, rb) == offsetof(esp_ds_p_data_t, Rb),
               "Rb offset must match");
_Static_assert(offsetof(m4_ds_params_t, m_prime) ==
                   offsetof(esp_ds_p_data_t, M_prime),
               "M_prime offset must match");
_Static_assert(offsetof(m4_ds_params_t, length) ==
                   offsetof(esp_ds_p_data_t, length),
               "length offset must match");
_Static_assert(sizeof(esp_ds_data_t) == M4_DSIGN_DS_RECORD_BYTES,
               "the encrypted DS record must be the m4ds record size");
_Static_assert(ESP_DS_IV_LEN == M4_DSIGN_IV_BYTES,
               "the DS IV length must match the core");

typedef struct {
    mbedtls_rsa_context rsa;
} device_key_t;

static void wipe(void *buffer, size_t length)
{
    volatile uint8_t *p = (volatile uint8_t *)buffer;

    while (length-- > 0u) {
        *p++ = 0;
    }
}

static bool irreversible_allowed(const m4_dsign_device_t *device)
{
    return M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE != 0 &&
           device->irreversible_authorized;
}

static bool read_field_u32(const esp_efuse_desc_t *field[], uint32_t *out)
{
    uint32_t value = 0;

    if (field == NULL || field[0] == NULL || out == NULL) {
        return false;
    }
    if (field[0]->bit_count == 0u || field[0]->bit_count > 32u) {
        return false;
    }
    if (esp_efuse_read_field_blob(field, &value, field[0]->bit_count) !=
        ESP_OK) {
        return false;
    }
    *out = value;
    return true;
}

static bool field_is_set(const esp_efuse_desc_t *field[])
{
    uint32_t value = 0;

    return read_field_u32(field, &value) && value != 0u;
}

static bool set_field_if_clear(const esp_efuse_desc_t *field[])
{
    uint32_t value = 0;

    if (!read_field_u32(field, &value)) {
        return false;
    }
    if (value != 0u) {
        return true;
    }
    return esp_efuse_write_field_bit(field) == ESP_OK;
}

static bool partition_matches(const esp_partition_t *partition)
{
    if (partition == NULL) {
        return false;
    }
    return m4_dsign_partition_identity_ok(
        partition->label, (uint32_t)partition->type,
        (uint32_t)partition->subtype, partition->size, partition->encrypted,
        partition->readonly);
}

static bool partition_ready(const m4_dsign_device_t *device)
{
    return device->partition != NULL && partition_matches(device->partition);
}

static int esp_rng(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    esp_fill_random(out, len);
    return 0;
}

// ------------------------------------------------------------- public PEM --

static const char base64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64_encode(const uint8_t *in, size_t len, uint8_t *out)
{
    size_t written = 0;
    size_t i = 0;

    while (i + 3u <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) |
                     in[i + 2];
        out[written++] = (uint8_t)base64_table[(v >> 18) & 0x3fu];
        out[written++] = (uint8_t)base64_table[(v >> 12) & 0x3fu];
        out[written++] = (uint8_t)base64_table[(v >> 6) & 0x3fu];
        out[written++] = (uint8_t)base64_table[v & 0x3fu];
        i += 3u;
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1u < len) {
            v |= (uint32_t)in[i + 1] << 8;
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

// Write a canonical PEM block. The station hashes exactly these bytes, so the
// line width and the trailing newline are part of the public-key hash.
static bool write_public_pem(m4_dsign_device_t *device,
                             const mbedtls_rsa_context *rsa)
{
    static const char header[] = "-----BEGIN PUBLIC KEY-----\n";
    static const char footer[] = "-----END PUBLIC KEY-----\n";
    mbedtls_pk_context pk;
    uint8_t der[512];
    uint8_t b64[700];
    size_t der_len;
    size_t b64_len;
    size_t out = 0;

    mbedtls_pk_init(&pk);
    if (mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
        mbedtls_rsa_copy(mbedtls_pk_rsa(pk), rsa) != 0) {
        mbedtls_pk_free(&pk);
        return false;
    }
    int written = mbedtls_pk_write_pubkey_der(&pk, der, sizeof(der));
    mbedtls_pk_free(&pk);
    if (written <= 0 || (size_t)written > sizeof(der)) {
        return false;
    }
    der_len = (size_t)written;
    const uint8_t *der_start = der + sizeof(der) - der_len;

    b64_len = base64_encode(der_start, der_len, b64);
    if (sizeof(header) - 1u + b64_len + (b64_len / 64u) + 1u +
            sizeof(footer) - 1u >=
        sizeof(device->public_pem)) {
        return false;
    }

    memcpy(device->public_pem + out, header, sizeof(header) - 1u);
    out += sizeof(header) - 1u;
    for (size_t i = 0; i < b64_len; i += 64u) {
        size_t chunk = b64_len - i;
        if (chunk > 64u) {
            chunk = 64u;
        }
        memcpy(device->public_pem + out, b64 + i, chunk);
        out += chunk;
        device->public_pem[out++] = '\n';
    }
    memcpy(device->public_pem + out, footer, sizeof(footer) - 1u);
    out += sizeof(footer) - 1u;
    device->public_pem_len = out;
    wipe(der, sizeof(der));
    wipe(b64, sizeof(b64));
    return true;
}

// ---------------------------------------------------------------- key ops --

static bool op_generate_key(void *ctx, m4_dsign_key_t *key)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (device->key_impl != NULL) {
        return false;
    }
    device_key_t *k = (device_key_t *)heap_caps_calloc(
        1, sizeof(*k), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (k == NULL) {
        return false;
    }
    mbedtls_rsa_init(&k->rsa);
    if (mbedtls_rsa_set_padding(&k->rsa, MBEDTLS_RSA_PKCS_V15,
                                MBEDTLS_MD_NONE) != 0 ||
        mbedtls_rsa_gen_key(&k->rsa, esp_rng, NULL, 3072, 65537) != 0) {
        mbedtls_rsa_free(&k->rsa);
        wipe(k, sizeof(*k));
        heap_caps_free(k);
        return false;
    }
    if (!write_public_pem(device, &k->rsa)) {
        mbedtls_rsa_free(&k->rsa);
        wipe(k, sizeof(*k));
        heap_caps_free(k);
        return false;
    }
    device->key_impl = k;
    key->impl = k;
    return true;
}

static void op_destroy_key(void *ctx, m4_dsign_key_t *key)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (device->key_impl != NULL) {
        device_key_t *k = (device_key_t *)device->key_impl;
        mbedtls_rsa_free(&k->rsa);
        wipe(k, sizeof(*k));
        heap_caps_free(k);
        device->key_impl = NULL;
    }
    if (key != NULL) {
        key->impl = NULL;
    }
    wipe(device->public_pem, sizeof(device->public_pem));
    device->public_pem_len = 0;
}

static bool op_build_params(void *ctx, const m4_dsign_key_t *key,
                            m4_ds_params_t *params)
{
    (void)ctx;
    device_key_t *k = (device_key_t *)key->impl;
    mbedtls_mpi n;
    mbedtls_mpi p;
    mbedtls_mpi q;
    mbedtls_mpi d;
    mbedtls_mpi e;
    uint8_t n_be[M4_DSIGN_RSA_BYTES];
    uint8_t d_be[M4_DSIGN_RSA_BYTES];
    bool ok = false;

    if (k == NULL) {
        return false;
    }
    mbedtls_mpi_init(&n);
    mbedtls_mpi_init(&p);
    mbedtls_mpi_init(&q);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&e);

    if (mbedtls_rsa_export(&k->rsa, &n, &p, &q, &d, &e) != 0) {
        goto out;
    }
    if (mbedtls_mpi_bitlen(&n) != 3072u) {
        goto out;
    }
    if (mbedtls_mpi_write_binary(&n, n_be, sizeof(n_be)) != 0) {
        goto out;
    }
    size_t d_len = mbedtls_mpi_size(&d);
    if (d_len == 0 || d_len > sizeof(d_be)) {
        goto out;
    }
    if (mbedtls_mpi_write_binary(&d, d_be, d_len) != 0) {
        goto out;
    }
    ok = m4_ds_params_from_rsa(n_be, sizeof(n_be), d_be, d_len, 3072,
                               M4_DS_PARAMS_MAX_BITS, params) ==
         M4_DS_PARAMS_OK;

out:
    mbedtls_mpi_free(&n);
    mbedtls_mpi_free(&p);
    mbedtls_mpi_free(&q);
    mbedtls_mpi_free(&d);
    mbedtls_mpi_free(&e);
    wipe(n_be, sizeof(n_be));
    wipe(d_be, sizeof(d_be));
    return ok;
}

static bool op_random(void *ctx, uint8_t *out, size_t len)
{
    (void)ctx;
    esp_fill_random(out, len);
    return true;
}

static bool op_sha256(void *ctx, const uint8_t *data, size_t len,
                      uint8_t out[M4_DSIGN_HASH_BYTES])
{
    (void)ctx;
    return mbedtls_sha256(data, len, out, 0) == 0;
}

static bool op_encrypt_params(void *ctx,
                              const m4_ds_params_t *params,
                              const uint8_t hmac_key[M4_DSIGN_HMAC_KEY_BYTES],
                              const uint8_t iv[M4_DSIGN_IV_BYTES],
                              uint8_t record[M4_DSIGN_DS_RECORD_BYTES])
{
    (void)ctx;
    esp_ds_p_data_t *plain = (esp_ds_p_data_t *)heap_caps_calloc(
        1, sizeof(*plain), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    esp_ds_data_t *data = (esp_ds_data_t *)heap_caps_calloc(
        1, sizeof(*data), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    bool ok = false;

    if (plain == NULL || data == NULL) {
        goto out;
    }
    if (!esp_ptr_internal(plain) || !esp_ptr_word_aligned(plain) ||
        !esp_ptr_internal(data) || !esp_ptr_word_aligned(data)) {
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
        wipe(plain, sizeof(*plain));
        heap_caps_free(plain);
    }
    if (data != NULL) {
        wipe(data, sizeof(*data));
        heap_caps_free(data);
    }
    return ok;
}

static bool op_ds_sign(void *ctx, const uint8_t message[M4_DSIGN_RSA_BYTES],
                       const uint8_t record[M4_DSIGN_DS_RECORD_BYTES],
                       uint8_t signature[M4_DSIGN_RSA_BYTES])
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;
    esp_ds_data_t *data;
    bool ok = false;

    if (!irreversible_allowed(device)) {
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
    wipe(data, sizeof(*data));
    heap_caps_free(data);
    return ok;
}

static bool op_verify(void *ctx, const m4_dsign_key_t *key,
                      const uint8_t digest[M4_DSIGN_HASH_BYTES],
                      const uint8_t signature[M4_DSIGN_RSA_BYTES])
{
    (void)ctx;
    device_key_t *k = (device_key_t *)key->impl;
    uint8_t sig_be[M4_DSIGN_RSA_BYTES];
    bool ok;

    if (k == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(sig_be); i++) {
        sig_be[i] = signature[sizeof(sig_be) - 1u - i];
    }
    ok = mbedtls_rsa_pkcs1_verify(&k->rsa, MBEDTLS_MD_SHA256,
                                  M4_DSIGN_HASH_BYTES, digest, sig_be) == 0;
    wipe(sig_be, sizeof(sig_be));
    return ok;
}

static bool op_public_key_hash(void *ctx, const m4_dsign_key_t *key,
                               uint8_t out[M4_DSIGN_HASH_BYTES])
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    (void)key;
    if (device->public_pem_len == 0) {
        return false;
    }
    return mbedtls_sha256(device->public_pem, device->public_pem_len, out, 0) ==
           0;
}

static bool op_verify_public(
    void *ctx, const uint8_t public_key_hash[M4_DSIGN_HASH_BYTES],
    const uint8_t digest[M4_DSIGN_HASH_BYTES],
    const uint8_t signature[M4_DSIGN_RSA_BYTES])
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;
    uint8_t pem[M4_DSIGN_DEVICE_PEM_MAX];
    size_t pem_len = 0;
    uint8_t hash[M4_DSIGN_HASH_BYTES];
    uint8_t sig_be[M4_DSIGN_RSA_BYTES];
    mbedtls_pk_context pk;
    bool ok = false;

    if (device->store.read_public_pem == NULL ||
        !device->store.read_public_pem(device->store.ctx, pem, sizeof(pem),
                                       &pem_len) ||
        pem_len == 0 || pem_len >= sizeof(pem)) {
        return false;
    }
    pem[pem_len] = '\0';
    if (mbedtls_sha256(pem, pem_len, hash, 0) != 0 ||
        memcmp(hash, public_key_hash, sizeof(hash)) != 0) {
        return false;
    }
    for (size_t i = 0; i < sizeof(sig_be); i++) {
        sig_be[i] = signature[sizeof(sig_be) - 1u - i];
    }
    mbedtls_pk_init(&pk);
    if (mbedtls_pk_parse_public_key(&pk, pem, pem_len + 1u) == 0 &&
        mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, M4_DSIGN_HASH_BYTES,
                          sig_be, sizeof(sig_be)) == 0) {
        ok = true;
    }
    mbedtls_pk_free(&pk);
    wipe(pem, sizeof(pem));
    wipe(hash, sizeof(hash));
    wipe(sig_be, sizeof(sig_be));
    return ok;
}

// ------------------------------------------------------------- fuse reads --

static uint32_t op_generation(void *ctx)
{
    uint32_t value = 0;

    (void)ctx;
    // A read failure must not look like generation 0, because 0 passes the
    // D_SIGN precondition. Fail closed with the largest value so the core
    // blocks.
    if (!read_field_u32(ESP_EFUSE_SECURE_VERSION, &value)) {
        return UINT32_MAX;
    }
    return value;
}

static bool op_secure_boot_enabled(void *ctx)
{
    (void)ctx;
    return field_is_set(ESP_EFUSE_SECURE_BOOT_EN);
}

static uint8_t op_spi_boot_crypt_cnt(void *ctx)
{
    uint32_t value = 0;

    (void)ctx;
    if (!read_field_u32(ESP_EFUSE_SPI_BOOT_CRYPT_CNT, &value)) {
        return 0;
    }
    return (uint8_t)value;
}

static uint8_t op_key_purpose_3(void *ctx)
{
    uint32_t value = 0;

    (void)ctx;
    if (!read_field_u32(ESP_EFUSE_KEY_PURPOSE_3, &value)) {
        return 0xffu;
    }
    return (uint8_t)value;
}

static bool op_rd_dis_key3(void *ctx)
{
    (void)ctx;
    return field_is_set(ESP_EFUSE_RD_DIS_BLOCK_KEY3);
}

static bool op_wr_dis_key3(void *ctx)
{
    (void)ctx;
    return field_is_set(ESP_EFUSE_WR_DIS_BLOCK_KEY3);
}

static bool op_wr_dis_purpose_3(void *ctx)
{
    (void)ctx;
    return field_is_set(ESP_EFUSE_WR_DIS_KEY_PURPOSE_3);
}

static bool op_wr_dis_rd_dis(void *ctx)
{
    (void)ctx;
    return field_is_set(ESP_EFUSE_WR_DIS_RD_DIS);
}

static bool op_key3_unused(void *ctx)
{
    (void)ctx;
    return esp_efuse_key_block_unused(EFUSE_BLK_KEY3);
}

static bool op_state_is_production_active(void *ctx)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    return device->store.state_is_production_active != NULL &&
           device->store.state_is_production_active(device->store.ctx);
}

// -------------------------------------------------------------- store ops --

static bool op_seal_unwrap(void *ctx)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!irreversible_allowed(device)) {
        return false;
    }
    return device->store.seal_unwrap != NULL &&
           device->store.seal_unwrap(device->store.ctx);
}

static bool op_next_state_chain(void *ctx, uint32_t *counter,
                                uint8_t prev_hash[M4_DSIGN_HASH_BYTES])
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    return device->store.next_state_chain != NULL &&
           device->store.next_state_chain(device->store.ctx, counter,
                                          prev_hash);
}

static bool op_write_pending(void *ctx, const m4_dsign_pending_t *pending)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!irreversible_allowed(device) || device->public_pem_len == 0) {
        return false;
    }
    return device->store.write_pending != NULL &&
           device->store.write_pending(device->store.ctx, pending,
                                       device->public_pem,
                                       device->public_pem_len);
}

static bool op_write_fault(void *ctx, const m4_dsign_result_t *result)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!irreversible_allowed(device)) {
        return false;
    }
    return device->store.write_fault != NULL &&
           device->store.write_fault(device->store.ctx, result);
}

static bool op_write_keys_ready(void *ctx, const m4_dsign_pending_t *pending)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!irreversible_allowed(device)) {
        return false;
    }
    return device->store.write_keys_ready != NULL &&
           device->store.write_keys_ready(device->store.ctx, pending);
}

static bool op_read_pending(void *ctx, m4_dsign_pending_t *pending)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    return device->store.read_pending != NULL &&
           device->store.read_pending(device->store.ctx, pending);
}

static bool op_verify_pending(void *ctx, const m4_dsign_pending_t *pending)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    return device->store.verify_pending != NULL &&
           device->store.verify_pending(device->store.ctx, pending);
}

static bool op_terminal_fault_recorded(void *ctx)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    return device->store.read_fault != NULL &&
           device->store.read_fault(device->store.ctx);
}

static bool op_keys_ready_recorded(void *ctx)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    return device->store.read_keys_ready != NULL &&
           device->store.read_keys_ready(device->store.ctx);
}

// --------------------------------------------------------------- m4ds ops --

static bool op_ds_erase(void *ctx)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!irreversible_allowed(device) || !partition_ready(device)) {
        return false;
    }
    return esp_partition_erase_range(device->partition, 0,
                                     M4_DSIGN_DS_PARTITION_BYTES) == ESP_OK;
}

static bool op_ds_write(void *ctx, const uint8_t *record, size_t len)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!irreversible_allowed(device) || !partition_ready(device) ||
        len != M4_DSIGN_DS_STORED_BYTES) {
        return false;
    }
    return esp_partition_write(device->partition, 0, record, len) == ESP_OK;
}

static bool op_ds_read(void *ctx, uint8_t *record, size_t len)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!partition_ready(device) || len != M4_DSIGN_DS_STORED_BYTES) {
        return false;
    }
    return esp_partition_read(device->partition, 0, record, len) == ESP_OK;
}

static bool op_ds_read_tail(void *ctx, uint8_t *tail, size_t len)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!partition_ready(device) ||
        len != M4_DSIGN_DS_PARTITION_BYTES - M4_DSIGN_DS_STORED_BYTES) {
        return false;
    }
    return esp_partition_read(device->partition, M4_DSIGN_DS_STORED_BYTES, tail,
                              len) == ESP_OK;
}

// --------------------------------------------------------------- burns -----

static bool op_burn_key3(void *ctx, const uint8_t key[M4_DSIGN_HMAC_KEY_BYTES])
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!irreversible_allowed(device) ||
        !esp_efuse_key_block_unused(EFUSE_BLK_KEY3)) {
        return false;
    }
    return esp_efuse_write_key(
               EFUSE_BLK_KEY3,
               ESP_EFUSE_KEY_PURPOSE_HMAC_DOWN_DIGITAL_SIGNATURE, key,
               M4_DSIGN_HMAC_KEY_BYTES) == ESP_OK;
}

static bool op_burn_wr_dis_rd_dis(void *ctx)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!irreversible_allowed(device)) {
        return false;
    }
    return set_field_if_clear(ESP_EFUSE_WR_DIS_RD_DIS);
}

static bool op_complete_key3_protection(void *ctx)
{
    m4_dsign_device_t *device = (m4_dsign_device_t *)ctx;

    if (!irreversible_allowed(device)) {
        return false;
    }
    // Only the three one-way bits. Never the key and never the purpose.
    if (!set_field_if_clear(ESP_EFUSE_RD_DIS_BLOCK_KEY3)) {
        return false;
    }
    if (!set_field_if_clear(ESP_EFUSE_WR_DIS_BLOCK_KEY3)) {
        return false;
    }
    if (!set_field_if_clear(ESP_EFUSE_WR_DIS_KEY_PURPOSE_3)) {
        return false;
    }
    return true;
}

// --------------------------------------------------------------- lifecycle --

esp_err_t m4_dsign_device_init(m4_dsign_device_t *device,
                               const m4_dsign_device_store_t *store,
                               const esp_partition_t *partition)
{
    if (device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    // Leave a failed init in a known, inert state instead of a partly
    // populated one. The interlock stays disarmed and no key is present.
    memset(device, 0, sizeof(*device));
    // The caller must pass the exact m4ds partition. A same-sized partition
    // with another label, type, subtype or flag is an application defect, and
    // accepting it would point every read and write at the wrong region.
    if (store == NULL || !partition_matches(partition)) {
        return ESP_ERR_INVALID_ARG;
    }
    device->store = *store;
    device->partition = partition;
    device->irreversible_authorized = false;
    device->key_impl = NULL;
    device->public_pem_len = 0;
    return ESP_OK;
}

esp_err_t m4_dsign_device_authorize(m4_dsign_device_t *device,
                                    const uint8_t token[32])
{
    if (device == NULL || token == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE == 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    bool nonzero = false;
    for (size_t i = 0; i < 32u; i++) {
        if (token[i] != 0u) {
            nonzero = true;
        }
    }
    if (!nonzero) {
        return ESP_ERR_INVALID_ARG;
    }
    device->irreversible_authorized = true;
    return ESP_OK;
}

bool m4_dsign_device_authorized(const m4_dsign_device_t *device)
{
    if (device == NULL) {
        return false;
    }
    return irreversible_allowed(device);
}

bool m4_dsign_device_preflight(const m4_dsign_device_t *device,
                               m4_dsign_result_t *result)
{
    bool allowed = m4_dsign_device_authorized(device);

    if (result != NULL) {
        memset(result, 0, sizeof(*result));
        if (!allowed) {
            // Not a crypto result. The device was never allowed to start, so
            // no section 13.6 row applies and no board state has changed.
            result->status = M4_DSIGN_BLOCKED;
            result->failed_step = M4_DSIGN_STEP_PRECONDITION;
            result->key3_state = M4_DSIGN_KEY3_BLANK;
            result->policy = M4_DSIGN_POLICY_NONE;
            result->why = "irreversible interlock is not armed";
        }
    }
    return allowed;
}

void m4_dsign_device_disarm(m4_dsign_device_t *device)
{
    if (device == NULL) {
        return;
    }
    device->irreversible_authorized = false;
    op_destroy_key(device, NULL);
}

static void build_main_ops(m4_dsign_device_t *device, m4_dsign_ops_t *ops)
{
    if (device == NULL || ops == NULL) {
        return;
    }
    memset(ops, 0, sizeof(*ops));
    ops->ctx = device;
    ops->generation = op_generation;
    ops->secure_boot_enabled = op_secure_boot_enabled;
    ops->spi_boot_crypt_cnt = op_spi_boot_crypt_cnt;
    ops->key_purpose_3 = op_key_purpose_3;
    ops->rd_dis_key3 = op_rd_dis_key3;
    ops->wr_dis_key3 = op_wr_dis_key3;
    ops->wr_dis_purpose_3 = op_wr_dis_purpose_3;
    ops->wr_dis_rd_dis = op_wr_dis_rd_dis;
    ops->key3_unused = op_key3_unused;
    ops->state_is_production_active = op_state_is_production_active;
    ops->seal_unwrap = op_seal_unwrap;
    ops->write_dsign_pending = op_write_pending;
    ops->write_dsign_fault = op_write_fault;
    ops->write_keys_ready = op_write_keys_ready;
    ops->next_state_chain = op_next_state_chain;
    ops->ds_erase = op_ds_erase;
    ops->ds_write = op_ds_write;
    ops->ds_read = op_ds_read;
    ops->ds_read_tail = op_ds_read_tail;
    ops->random = op_random;
    ops->generate_key = op_generate_key;
    ops->destroy_key = op_destroy_key;
    ops->build_params = op_build_params;
    ops->encrypt_params = op_encrypt_params;
    ops->ds_sign = op_ds_sign;
    ops->verify = op_verify;
    ops->public_key_hash = op_public_key_hash;
    ops->sha256 = op_sha256;
    ops->burn_key3 = op_burn_key3;
    ops->burn_wr_dis_rd_dis = op_burn_wr_dis_rd_dis;
    ops->power_lost = NULL;
}

static void build_resume_ops(m4_dsign_device_t *device,
                             m4_dsign_resume_ops_t *ops)
{
    if (device == NULL || ops == NULL) {
        return;
    }
    memset(ops, 0, sizeof(*ops));
    ops->ctx = device;
    ops->key3_unused = op_key3_unused;
    ops->key_purpose_3 = op_key_purpose_3;
    ops->rd_dis_key3 = op_rd_dis_key3;
    ops->wr_dis_key3 = op_wr_dis_key3;
    ops->wr_dis_purpose_3 = op_wr_dis_purpose_3;
    ops->wr_dis_rd_dis = op_wr_dis_rd_dis;
    ops->complete_key3_protection = op_complete_key3_protection;
    ops->ds_read = op_ds_read;
    ops->ds_read_tail = op_ds_read_tail;
    ops->read_dsign_pending = op_read_pending;
    ops->verify_dsign_pending = op_verify_pending;
    ops->terminal_fault_recorded = op_terminal_fault_recorded;
    ops->keys_ready_recorded = op_keys_ready_recorded;
    ops->ds_sign = op_ds_sign;
    ops->verify_public = op_verify_public;
    ops->sha256 = op_sha256;
    ops->burn_wr_dis_rd_dis = op_burn_wr_dis_rd_dis;
    ops->write_keys_ready = op_write_keys_ready;
    ops->write_dsign_fault = op_write_fault;
    ops->power_lost = NULL;
}

// ------------------------------------------------------------ entry points --

m4_dsign_status_t m4_dsign_device_run(
    m4_dsign_device_t *device, const uint8_t device_mac[M4_DSIGN_MAC_BYTES],
    m4_dsign_result_t *result)
{
    m4_dsign_ops_t ops;
    m4_dsign_status_t status;

    if (!m4_dsign_device_preflight(device, result)) {
        return M4_DSIGN_BLOCKED;
    }
    build_main_ops(device, &ops);

    // ESP32-S3 HWRNG only guarantees true random output while the RF subsystem
    // or the internal entropy source is active. The second-stage bootloader
    // disables its ADC-based source before handing over to the application, so
    // the RSA-3072 keypair and the temporary DS HMAC key must be generated
    // inside an explicit entropy window. No ADC or RF user runs in this window,
    // and the source is disabled before control returns to the caller.
    bootloader_random_enable();
    status = m4_dsign_run(&ops, device_mac, result);
    bootloader_random_disable();
    return status;
}

m4_dsign_status_t m4_dsign_device_resume(
    m4_dsign_device_t *device, const uint8_t device_mac[M4_DSIGN_MAC_BYTES],
    m4_dsign_result_t *result)
{
    m4_dsign_resume_ops_t ops;

    if (!m4_dsign_device_preflight(device, result)) {
        return M4_DSIGN_BLOCKED;
    }
    build_resume_ops(device, &ops);
    return m4_dsign_resume(&ops, device_mac, result);
}
