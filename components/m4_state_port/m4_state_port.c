// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 provisioning-state NVS port.
//
// The lifecycle rules live in the pure m4_provisioning_state.c core. This file
// only maps the operations table onto NVS, the HMAC peripheral and mbedTLS.
// The wire format stays the core's canonical 128-byte encoding, so a host
// fixture and the device seal exactly the same bytes.

#include "m4_state_port.h"

#if !defined(ESP_PLATFORM)
#error "m4_state_port.c is an ESP-IDF only source"
#endif

#include <stddef.h>
#include <string.h>

#include "esp_err.h"
#include "esp_hmac.h"

#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

_Static_assert(M4_STATE_RECORD_BYTES == 128u,
               "the NVS blob must hold the 128-byte record");
_Static_assert(M4_STATE_FIELDS_BYTES == 96u,
               "the HMAC must cover the first 96 bytes");
_Static_assert(M4_STATE_PORT_KEY_BYTES == 32u,
               "K_state must be a 32-byte HMAC key");
_Static_assert(M4_STATE_PORT_KSTATE_DOMAIN_BYTES + 1u ==
                   sizeof(M4_STATE_PORT_KSTATE_DOMAIN),
               "the K_state domain length must match the string literal");
_Static_assert(M4_STATE_PORT_HMAC_KEY == HMAC_KEY2,
               "the K_state key id must match the D_ROOT eFuse block");

static const char *const SLOT_KEYS[M4_STATE_SLOTS] = {"slot0", "slot1"};

static bool slot_key(unsigned slot, const char **out)
{
    if (slot >= M4_STATE_SLOTS) {
        return false;
    }
    *out = SLOT_KEYS[slot];
    return true;
}

static void zeroise(void *buffer, size_t len)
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

static bool ct_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    volatile uint8_t diff = 0u;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

static bool derive_kstate(uint8_t out[M4_STATE_PORT_KEY_BYTES])
{
    esp_err_t rc = esp_hmac_calculate(
        (hmac_key_id_t)M4_STATE_PORT_HMAC_KEY,
        (const uint8_t *)M4_STATE_PORT_KSTATE_DOMAIN,
        (int)M4_STATE_PORT_KSTATE_DOMAIN_BYTES, out);
    if (rc != ESP_OK) {
        zeroise(out, M4_STATE_PORT_KEY_BYTES);
        return false;
    }
    return true;
}

static bool record_hmac(const uint8_t fields[M4_STATE_FIELDS_BYTES],
                        uint8_t out[M4_STATE_HASH_BYTES])
{
    uint8_t kstate[M4_STATE_PORT_KEY_BYTES];
    if (!derive_kstate(kstate)) {
        return false;
    }
    const mbedtls_md_info_t *info =
        mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    int rc = info == NULL ? -1 : mbedtls_md_hmac(
        info, kstate, M4_STATE_PORT_KEY_BYTES, fields,
        M4_STATE_FIELDS_BYTES, out);
    zeroise(kstate, sizeof(kstate));
    return rc == 0;
}

static bool port_read_slot(void *ctx, unsigned slot,
                           m4_state_record_t *record)
{
    m4_state_port_t *port = (m4_state_port_t *)ctx;
    const char *key = NULL;
    if (port == NULL || !port->open || record == NULL ||
        !slot_key(slot, &key)) {
        return false;
    }

    uint8_t bytes[M4_STATE_RECORD_BYTES];
    size_t len = sizeof(bytes);
    esp_err_t rc = nvs_get_blob(port->handle, key, bytes, &len);
    if (rc != ESP_OK || len != sizeof(bytes)) {
        zeroise(bytes, sizeof(bytes));
        return false;
    }
    m4_state_record_decode(bytes, record);
    zeroise(bytes, sizeof(bytes));
    return true;
}

static bool port_write_slot(void *ctx, unsigned slot,
                            const m4_state_record_t *record)
{
    m4_state_port_t *port = (m4_state_port_t *)ctx;
    const char *key = NULL;
    if (port == NULL || !port->open || record == NULL ||
        !slot_key(slot, &key)) {
        return false;
    }

    uint8_t bytes[M4_STATE_RECORD_BYTES];
    m4_state_record_encode(record, bytes);
    esp_err_t rc = nvs_set_blob(port->handle, key, bytes, sizeof(bytes));
    if (rc == ESP_OK) {
        rc = nvs_commit(port->handle);
    }
    zeroise(bytes, sizeof(bytes));
    return rc == ESP_OK;
}

static bool port_seal_record(void *ctx, m4_state_record_t *record)
{
    m4_state_port_t *port = (m4_state_port_t *)ctx;
    if (port == NULL || record == NULL) {
        return false;
    }

    uint8_t bytes[M4_STATE_RECORD_BYTES];
    m4_state_record_encode(record, bytes);
    bool ok = record_hmac(bytes, bytes + M4_STATE_FIELDS_BYTES);
    if (ok) {
        m4_state_record_decode(bytes, record);
    }
    zeroise(bytes, sizeof(bytes));
    return ok;
}

static bool port_verify_record(void *ctx, const m4_state_record_t *record)
{
    m4_state_port_t *port = (m4_state_port_t *)ctx;
    if (port == NULL || record == NULL) {
        return false;
    }

    uint8_t bytes[M4_STATE_RECORD_BYTES];
    uint8_t tag[M4_STATE_HASH_BYTES];
    m4_state_record_encode(record, bytes);
    bool ok = record_hmac(bytes, tag) &&
              ct_equal(tag, bytes + M4_STATE_FIELDS_BYTES,
                       M4_STATE_HASH_BYTES);
    zeroise(bytes, sizeof(bytes));
    zeroise(tag, sizeof(tag));
    return ok;
}

static bool port_hash_record(void *ctx, const m4_state_record_t *record,
                             bool include_hmac,
                             uint8_t out[M4_STATE_HASH_BYTES])
{
    m4_state_port_t *port = (m4_state_port_t *)ctx;
    if (port == NULL || record == NULL || out == NULL) {
        return false;
    }

    uint8_t bytes[M4_STATE_RECORD_BYTES];
    m4_state_record_encode(record, bytes);
    size_t len = include_hmac ? M4_STATE_RECORD_BYTES : M4_STATE_FIELDS_BYTES;
    int rc = mbedtls_sha256(bytes, len, out, 0);
    zeroise(bytes, sizeof(bytes));
    return rc == 0;
}

static bool port_identity_present(void *ctx)
{
    m4_state_port_t *port = (m4_state_port_t *)ctx;
    if (port == NULL || port->config.identity_present == NULL) {
        return false;
    }
    return port->config.identity_present(port->config.identity_ctx);
}

static bool port_identity_digest(void *ctx,
                                 uint8_t out[M4_STATE_IDENTITY_BYTES])
{
    m4_state_port_t *port = (m4_state_port_t *)ctx;
    if (port == NULL || out == NULL ||
        port->config.identity_digest == NULL) {
        return false;
    }
    return port->config.identity_digest(port->config.identity_ctx, out);
}

static bool port_power_lost(void *ctx, m4_state_point_t point)
{
    m4_state_port_t *port = (m4_state_port_t *)ctx;
    if (port == NULL || port->config.power_lost == NULL) {
        return false;
    }
    return port->config.power_lost(port->config.power_ctx, point);
}

bool m4_state_port_init(m4_state_port_t *port,
                        const m4_state_port_config_t *config)
{
    if (port == NULL) {
        return false;
    }
    memset(port, 0, sizeof(*port));
    if (config != NULL) {
        port->config = *config;
    }
    if (port->config.namespace_name == NULL) {
        port->config.namespace_name = M4_STATE_PORT_DEFAULT_NAMESPACE;
    }

    esp_err_t rc = nvs_open(port->config.namespace_name, NVS_READWRITE,
                            &port->handle);
    if (rc != ESP_OK) {
        return false;
    }
    port->open = true;
    port->ops = (m4_state_ops_t){
        .ctx = port,
        .read_slot = port_read_slot,
        .write_slot = port_write_slot,
        .seal_record = port_seal_record,
        .verify_record = port_verify_record,
        .hash_record = port_hash_record,
        .identity_present = port_identity_present,
        .identity_digest = port_identity_digest,
        .power_lost = port_power_lost,
    };
    return true;
}

void m4_state_port_deinit(m4_state_port_t *port)
{
    if (port == NULL) {
        return;
    }
    if (port->open) {
        nvs_close(port->handle);
    }
    memset(port, 0, sizeof(*port));
}

const m4_state_ops_t *m4_state_port_ops(m4_state_port_t *port)
{
    if (port == NULL || !port->open) {
        return NULL;
    }
    return &port->ops;
}
