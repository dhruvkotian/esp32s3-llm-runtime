// SPDX-License-Identifier: GPL-3.0-only
// Authenticated persistent store for the D_SIGN qualification sequence.

#include "m4q_store.h"

#include <stdio.h>
#include <string.h>

#include "esp_hmac.h"
#include "esp_efuse_chip.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

#include "m4q_crypto.h"
#include "m4q_efuse.h"
#include "m4q_flash.h"
#include "m4q_test_key.h"

#define M4Q_NS "m4dsq"
#define M4Q_KEY_PENDING "pend"
#define M4Q_KEY_PEM "pem"
#define M4Q_KEY_READY "ready"
#define M4Q_KEY_FAULT "fault"
#define M4Q_KEY_PROD "prod"

#define M4Q_PENDING_PAYLOAD (M4_DSIGN_PENDING_BYTES - M4_DSIGN_HASH_BYTES)
#define M4Q_READY_PAYLOAD 108u
#define M4Q_READY_SEALED (M4Q_READY_PAYLOAD + M4_DSIGN_HASH_BYTES)

#define M4Q_FAULT_PAYLOAD                                                  \
    (5u * 4u + M4_DSIGN_ATTEMPT_BYTES + 2u * M4_DSIGN_HASH_BYTES)
#define M4Q_FAULT_SEALED (M4Q_FAULT_PAYLOAD + M4_DSIGN_HASH_BYTES)

typedef struct {
    uint32_t status;
    uint32_t step;
    uint32_t key3_state;
    uint32_t policy;
    uint32_t generation;
    uint8_t attempt_id[M4_DSIGN_ATTEMPT_BYTES];
    uint8_t public_key_hash[M4_DSIGN_HASH_BYTES];
    uint8_t ds_record_hash[M4_DSIGN_HASH_BYTES];
} m4q_fault_t;

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool constant_time_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

static bool seal(const uint8_t key[32], const uint8_t *data, size_t len,
                 uint8_t out[M4_DSIGN_HASH_BYTES])
{
    const mbedtls_md_info_t *info =
        mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == NULL) {
        return false;
    }
    return mbedtls_md_hmac(info, key, 32u, data, len, out) == 0;
}

static void pending_decode(const uint8_t in[M4_DSIGN_PENDING_BYTES],
                           m4_dsign_pending_t *pending)
{
    const uint8_t *p = in;
    memset(pending, 0, sizeof(*pending));
    memcpy(pending->magic, p, 4);
    p += 4;
    pending->version = get_u16(p);
    p += 2;
    pending->flags = get_u16(p);
    p += 2;
    pending->counter = get_u32(p);
    p += 4;
    memcpy(pending->public_key_hash, p, M4_DSIGN_HASH_BYTES);
    p += M4_DSIGN_HASH_BYTES;
    memcpy(pending->ds_record_hash, p, M4_DSIGN_HASH_BYTES);
    p += M4_DSIGN_HASH_BYTES;
    memcpy(pending->attempt_id, p, M4_DSIGN_ATTEMPT_BYTES);
    p += M4_DSIGN_ATTEMPT_BYTES;
    memcpy(pending->prev_hash, p, M4_DSIGN_HASH_BYTES);
    p += M4_DSIGN_HASH_BYTES;
    memcpy(pending->hmac, p, M4_DSIGN_HASH_BYTES);
}

static void ready_encode(const m4_dsign_pending_t *pending,
                         const uint8_t prev_hash[M4_DSIGN_HASH_BYTES],
                         uint8_t out[M4Q_READY_PAYLOAD])
{
    memset(out, 0, M4Q_READY_PAYLOAD);
    out[0] = 'M';
    out[1] = '4';
    out[2] = 'Q';
    out[3] = 'R';
    put_u16(out + 4, 1u);
    put_u16(out + 6, 0u);
    put_u32(out + 8, pending->counter);
    memcpy(out + 12, pending->public_key_hash, M4_DSIGN_HASH_BYTES);
    memcpy(out + 44, pending->ds_record_hash, M4_DSIGN_HASH_BYTES);
    memcpy(out + 76, prev_hash, M4_DSIGN_HASH_BYTES);
}

static bool ready_decode(const uint8_t in[M4Q_READY_SEALED],
                         m4_dsign_pending_t *pending)
{
    if (memcmp(in, "M4QR", 4) != 0 || get_u16(in + 4) != 1u ||
        get_u16(in + 6) != 0u) {
        return false;
    }
    memset(pending, 0, sizeof(*pending));
    memcpy(pending->magic, "M4DP", 4);
    pending->version = M4_DSIGN_PENDING_VERSION;
    pending->counter = get_u32(in + 8);
    memcpy(pending->public_key_hash, in + 12, M4_DSIGN_HASH_BYTES);
    memcpy(pending->ds_record_hash, in + 44, M4_DSIGN_HASH_BYTES);
    memcpy(pending->prev_hash, in + 76, M4_DSIGN_HASH_BYTES);
    return true;
}

static void fault_encode(const m4q_fault_t *f, uint8_t out[M4Q_FAULT_PAYLOAD])
{
    memset(out, 0, M4Q_FAULT_PAYLOAD);
    put_u32(out + 0, f->status);
    put_u32(out + 4, f->step);
    put_u32(out + 8, f->key3_state);
    put_u32(out + 12, f->policy);
    put_u32(out + 16, f->generation);
    memcpy(out + 20, f->attempt_id, M4_DSIGN_ATTEMPT_BYTES);
    memcpy(out + 20 + M4_DSIGN_ATTEMPT_BYTES, f->public_key_hash,
           M4_DSIGN_HASH_BYTES);
    memcpy(out + 20 + M4_DSIGN_ATTEMPT_BYTES + M4_DSIGN_HASH_BYTES,
           f->ds_record_hash, M4_DSIGN_HASH_BYTES);
}

static bool read_blob(m4q_store_t *s, const char *key, uint8_t *blob,
                      size_t expected)
{
    size_t len = expected;
    return s != NULL && s->open &&
           nvs_get_blob(s->nvs, key, blob, &len) == ESP_OK && len == expected;
}

static bool seal_record(m4q_store_t *s, const uint8_t *payload,
                        size_t payload_len, uint8_t *out, size_t out_len)
{
    if (s == NULL || !s->kstate_ready || payload == NULL || out == NULL ||
        out_len != payload_len + M4_DSIGN_HASH_BYTES) {
        return false;
    }
    memcpy(out, payload, payload_len);
    return seal(s->state_key, payload, payload_len,
                out + payload_len);
}

static bool verify_record(m4q_store_t *s, const uint8_t *blob,
                          size_t payload_len)
{
    uint8_t tag[M4_DSIGN_HASH_BYTES];
    bool ok;

    if (s == NULL || !s->kstate_ready || blob == NULL) {
        return false;
    }
    ok = seal(s->state_key, blob, payload_len, tag) &&
         constant_time_equal(tag, blob + payload_len, M4_DSIGN_HASH_BYTES);
    m4q_wipe(tag, sizeof(tag));
    return ok;
}

// ------------------------------------------------------- adapter backend ---
//
// The frozen adapter consumes this exact table. The staged engine above uses
// the public functions directly, but the table stays populated so a build can
// also exercise m4_dsign_device_init() against the same authenticated store.

static bool op_read_pending(void *ctx, m4_dsign_pending_t *pending)
{
    return m4q_store_read_pending((m4q_store_t *)ctx, pending);
}

static bool op_verify_pending(void *ctx, const m4_dsign_pending_t *pending)
{
    return m4q_store_verify_pending((m4q_store_t *)ctx, pending);
}

static bool op_write_pending(void *ctx, const m4_dsign_pending_t *pending,
                             const uint8_t *pem, size_t pem_len)
{
    return m4q_store_write_pending((m4q_store_t *)ctx, pending, pem, pem_len);
}

static bool op_read_fault(void *ctx)
{
    return m4q_store_read_fault((m4q_store_t *)ctx);
}

static bool op_write_fault(void *ctx, const m4_dsign_result_t *result)
{
    return m4q_store_write_fault((m4q_store_t *)ctx, result);
}

static bool op_read_keys_ready(void *ctx)
{
    m4_dsign_pending_t ready;
    return m4q_store_read_ready((m4q_store_t *)ctx, &ready);
}

static bool op_write_keys_ready(void *ctx,
                                const m4_dsign_pending_t *pending)
{
    return m4q_store_write_ready((m4q_store_t *)ctx, pending);
}

static bool op_read_public_pem(void *ctx, uint8_t *out, size_t cap,
                               size_t *len)
{
    return m4q_store_read_public_pem((m4q_store_t *)ctx, out, cap, len);
}

static bool op_next_state_chain(void *ctx, uint32_t *counter,
                                uint8_t prev_hash[M4_DSIGN_HASH_BYTES])
{
    return m4q_store_next_chain((m4q_store_t *)ctx, counter, prev_hash);
}

static bool op_state_is_production_active(void *ctx)
{
    return m4q_store_production_active((m4q_store_t *)ctx);
}

static bool op_seal_unwrap(void *ctx)
{
    return m4q_store_seal_unwrap((m4q_store_t *)ctx);
}

// ------------------------------------------------------------ public API ---

esp_err_t m4q_store_init(m4q_store_t *store)
{
    esp_err_t err;
    m4q_efuse_snapshot_t snapshot;

    if (store == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(store, 0, sizeof(*store));
    err = nvs_open(M4Q_NS, NVS_READWRITE, &store->nvs);
    if (err != ESP_OK) {
        return err;
    }
    store->open = true;

    if (m4q_efuse_read_snapshot(&snapshot) == ESP_OK &&
        !snapshot.block_unused[2] &&
        snapshot.purpose[2] == (uint8_t)ESP_EFUSE_KEY_PURPOSE_HMAC_UP &&
        snapshot.rd_dis_key2 &&
        esp_hmac_calculate(HMAC_KEY2, (const uint8_t *)M4Q_LABEL_STATE,
                           M4Q_LABEL_STATE_LEN,
                           store->state_key) == ESP_OK) {
        store->kstate_ready = true;
    }

    store->ops.ctx = store;
    store->ops.read_pending = op_read_pending;
    store->ops.verify_pending = op_verify_pending;
    store->ops.write_pending = op_write_pending;
    store->ops.read_fault = op_read_fault;
    store->ops.write_fault = op_write_fault;
    store->ops.read_keys_ready = op_read_keys_ready;
    store->ops.write_keys_ready = op_write_keys_ready;
    store->ops.read_public_pem = op_read_public_pem;
    store->ops.next_state_chain = op_next_state_chain;
    store->ops.state_is_production_active = op_state_is_production_active;
    store->ops.seal_unwrap = op_seal_unwrap;
    return ESP_OK;
}

void m4q_store_deinit(m4q_store_t *store)
{
    if (store == NULL) {
        return;
    }
    if (store->open) {
        nvs_close(store->nvs);
    }
    m4q_wipe(store->state_key, sizeof(store->state_key));
    memset(store, 0, sizeof(*store));
}

bool m4q_store_kstate_ready(const m4q_store_t *store)
{
    return store != NULL && store->kstate_ready;
}

const m4_dsign_device_store_t *m4q_store_ops(m4q_store_t *store)
{
    return store != NULL ? &store->ops : NULL;
}

bool m4q_store_read_pending(m4q_store_t *store, m4_dsign_pending_t *pending)
{
    uint8_t blob[M4_DSIGN_PENDING_BYTES];
    bool ok;

    if (pending == NULL || !read_blob(store, M4Q_KEY_PENDING, blob,
                                      sizeof(blob))) {
        return false;
    }
    pending_decode(blob, pending);
    ok = pending->magic[0] == M4_DSIGN_PENDING_MAGIC0 &&
         pending->magic[1] == M4_DSIGN_PENDING_MAGIC1 &&
         pending->magic[2] == M4_DSIGN_PENDING_MAGIC2 &&
         pending->magic[3] == M4_DSIGN_PENDING_MAGIC3 &&
         pending->version == M4_DSIGN_PENDING_VERSION;
    m4q_wipe(blob, sizeof(blob));
    return ok;
}

bool m4q_store_verify_pending(m4q_store_t *store,
                              const m4_dsign_pending_t *pending)
{
    uint8_t blob[M4_DSIGN_PENDING_BYTES];
    bool ok;

    if (pending == NULL) {
        return false;
    }
    m4_dsign_pending_encode(pending, blob);
    ok = verify_record(store, blob, M4Q_PENDING_PAYLOAD);
    m4q_wipe(blob, sizeof(blob));
    return ok;
}

bool m4q_store_write_pending(m4q_store_t *store,
                             const m4_dsign_pending_t *pending,
                             const uint8_t *pem, size_t pem_len)
{
    uint8_t payload[M4Q_PENDING_PAYLOAD];
    uint8_t blob[M4_DSIGN_PENDING_BYTES];
    bool ok;

    if (store == NULL || pending == NULL || pem == NULL || pem_len == 0u ||
        pem_len >= M4_DSIGN_DEVICE_PEM_MAX || !store->kstate_ready) {
        return false;
    }
    m4_dsign_pending_encode(pending, blob);
    memcpy(payload, blob, M4Q_PENDING_PAYLOAD);
    ok = seal_record(store, payload, sizeof(payload), blob, sizeof(blob));
    if (ok) {
        ok = nvs_set_blob(store->nvs, M4Q_KEY_PENDING, blob, sizeof(blob)) ==
                 ESP_OK &&
             nvs_set_blob(store->nvs, M4Q_KEY_PEM, pem, pem_len) == ESP_OK &&
             nvs_commit(store->nvs) == ESP_OK;
    }
    m4q_wipe(payload, sizeof(payload));
    m4q_wipe(blob, sizeof(blob));
    return ok;
}

bool m4q_store_read_ready(m4q_store_t *store, m4_dsign_pending_t *ready)
{
    uint8_t blob[M4Q_READY_SEALED];
    bool ok;

    if (ready == NULL || !read_blob(store, M4Q_KEY_READY, blob,
                                    sizeof(blob))) {
        return false;
    }
    ok = verify_record(store, blob, M4Q_READY_PAYLOAD) &&
         ready_decode(blob, ready);
    m4q_wipe(blob, sizeof(blob));
    return ok;
}

bool m4q_store_write_ready(m4q_store_t *store,
                           const m4_dsign_pending_t *pending)
{
    uint8_t pending_blob[M4_DSIGN_PENDING_BYTES];
    uint8_t payload[M4Q_READY_PAYLOAD];
    uint8_t blob[M4Q_READY_SEALED];
    uint8_t prev[M4_DSIGN_HASH_BYTES];
    bool ok;

    if (store == NULL || pending == NULL || !store->kstate_ready) {
        return false;
    }
    if (!read_blob(store, M4Q_KEY_PENDING, pending_blob,
                   sizeof(pending_blob)) ||
        !verify_record(store, pending_blob, M4Q_PENDING_PAYLOAD) ||
        !m4q_sha256(pending_blob, sizeof(pending_blob), prev)) {
        return false;
    }
    ready_encode(pending, prev, payload);
    ok = seal_record(store, payload, sizeof(payload), blob, sizeof(blob));
    if (ok) {
        // keys_ready and the removal of dsign_pending commit together. A
        // reset before the commit leaves the pending record in place.
        ok = nvs_set_blob(store->nvs, M4Q_KEY_READY, blob, sizeof(blob)) ==
                 ESP_OK &&
             nvs_erase_key(store->nvs, M4Q_KEY_PENDING) == ESP_OK &&
             nvs_commit(store->nvs) == ESP_OK;
    }
    m4q_wipe(pending_blob, sizeof(pending_blob));
    m4q_wipe(payload, sizeof(payload));
    m4q_wipe(blob, sizeof(blob));
    m4q_wipe(prev, sizeof(prev));
    return ok;
}

bool m4q_store_read_fault(m4q_store_t *store)
{
    uint8_t blob[M4Q_FAULT_SEALED];
    return read_blob(store, M4Q_KEY_FAULT, blob, sizeof(blob)) &&
           verify_record(store, blob, M4Q_FAULT_PAYLOAD);
}

bool m4q_store_write_fault(m4q_store_t *store,
                           const m4_dsign_result_t *result)
{
    m4q_fault_t f;
    uint8_t payload[M4Q_FAULT_PAYLOAD];
    uint8_t blob[M4Q_FAULT_SEALED];
    bool ok;

    if (store == NULL || result == NULL || !store->kstate_ready) {
        return false;
    }
    memset(&f, 0, sizeof(f));
    f.status = (uint32_t)result->status;
    f.step = (uint32_t)result->failed_step;
    f.key3_state = (uint32_t)result->key3_state;
    f.policy = (uint32_t)result->policy;
    f.generation = result->generation;
    memcpy(f.attempt_id, result->attempt_id, M4_DSIGN_ATTEMPT_BYTES);
    memcpy(f.public_key_hash, result->public_key_hash, M4_DSIGN_HASH_BYTES);
    memcpy(f.ds_record_hash, result->ds_record_hash, M4_DSIGN_HASH_BYTES);
    fault_encode(&f, payload);
    ok = seal_record(store, payload, sizeof(payload), blob, sizeof(blob));
    if (ok) {
        ok = nvs_set_blob(store->nvs, M4Q_KEY_FAULT, blob, sizeof(blob)) ==
                 ESP_OK &&
             nvs_commit(store->nvs) == ESP_OK;
    }
    m4q_wipe(&f, sizeof(f));
    m4q_wipe(payload, sizeof(payload));
    m4q_wipe(blob, sizeof(blob));
    return ok;
}

bool m4q_store_read_public_pem(m4q_store_t *store, uint8_t *out, size_t cap,
                               size_t *len)
{
    size_t size = cap;

    if (store == NULL || out == NULL || len == NULL || cap < 2u) {
        return false;
    }
    if (nvs_get_blob(store->nvs, M4Q_KEY_PEM, out, &size) != ESP_OK ||
        size == 0u || size >= cap) {
        return false;
    }
    // NVS stores exactly the PEM bytes, without the terminating NUL. Every
    // caller gets the same C string the generator produced.
    out[size] = '\0';
    *len = size;
    return true;
}

bool m4q_store_next_chain(m4q_store_t *store, uint32_t *counter,
                          uint8_t prev_hash[M4_DSIGN_HASH_BYTES])
{
    uint8_t blob[M4Q_READY_SEALED];
    uint8_t pend[M4_DSIGN_PENDING_BYTES];
    m4_dsign_pending_t record;
    bool have = false;
    size_t len = 0;

    if (store == NULL || counter == NULL || prev_hash == NULL ||
        !store->kstate_ready) {
        return false;
    }
    if (read_blob(store, M4Q_KEY_READY, blob, sizeof(blob)) &&
        verify_record(store, blob, M4Q_READY_PAYLOAD) &&
        ready_decode(blob, &record)) {
        len = sizeof(blob);
        *counter = record.counter + 1u;
        have = m4q_sha256(blob, len, prev_hash);
    } else if (read_blob(store, M4Q_KEY_PENDING, pend, sizeof(pend)) &&
               verify_record(store, pend, M4Q_PENDING_PAYLOAD)) {
        pending_decode(pend, &record);
        *counter = record.counter + 1u;
        have = m4q_sha256(pend, sizeof(pend), prev_hash);
    } else {
        *counter = 1u;
        memset(prev_hash, 0, M4_DSIGN_HASH_BYTES);
        have = true;
    }
    m4q_wipe(blob, sizeof(blob));
    m4q_wipe(pend, sizeof(pend));
    m4q_wipe(&record, sizeof(record));
    return have;
}

bool m4q_store_production_active(m4q_store_t *store)
{
    uint8_t value = 0;
    esp_err_t err;

    if (store == NULL || !store->open) {
        return true;
    }
    err = nvs_get_u8(store->nvs, M4Q_KEY_PROD, &value);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return false;
    }
    if (err != ESP_OK) {
        return true;
    }
    return value != 0u;
}

bool m4q_store_seal_unwrap(m4q_store_t *store)
{
    (void)store;
    return m4q_flash_seal_unwrap();
}

bool m4q_store_erase_attempt(m4q_store_t *store)
{
    m4_dsign_pending_t ready;
    esp_err_t e1;
    esp_err_t e2;
    esp_err_t e3;

    if (store == NULL || !store->open) {
        return false;
    }
    // Never clear a completed identity. A pre-KEY3 fault is recoverable by
    // section 13.6 (erase and rewrite m4ds, restart from step 4), so it is
    // cleared here only after the engine has proved KEY3 is blank.
    if (m4q_store_read_ready(store, &ready)) {
        return false;
    }
    e1 = nvs_erase_key(store->nvs, M4Q_KEY_PENDING);
    e2 = nvs_erase_key(store->nvs, M4Q_KEY_PEM);
    e3 = nvs_erase_key(store->nvs, M4Q_KEY_FAULT);
    if ((e1 != ESP_OK && e1 != ESP_ERR_NVS_NOT_FOUND) ||
        (e2 != ESP_OK && e2 != ESP_ERR_NVS_NOT_FOUND) ||
        (e3 != ESP_OK && e3 != ESP_ERR_NVS_NOT_FOUND)) {
        return false;
    }
    return nvs_commit(store->nvs) == ESP_OK;
}

void m4q_store_print_state(m4q_store_t *store)
{
    m4_dsign_pending_t pending;
    bool have_pending;
    bool pending_ok;
    bool fault;

    if (store == NULL || !store->open) {
        printf("[store] not open\n");
        return;
    }
    printf("[store] K_state %s\n",
           store->kstate_ready ? "available" : "unavailable (KEY2 not ready)");
    have_pending = m4q_store_read_pending(store, &pending);
    pending_ok = have_pending && m4q_store_verify_pending(store, &pending);
    printf("[store] dsign_pending %s\n",
           have_pending ? (pending_ok ? "present, authenticated" :
                                        "present, AUTHENTICATION FAILED")
                        : "absent");
    if (have_pending) {
        printf("[store] pending counter %u\n", (unsigned)pending.counter);
    }
    fault = m4q_store_read_fault(store);
    printf("[store] terminal fault %s\n",
           fault ? "recorded, AUTHENTICATED" : "none");
    if (m4q_store_read_ready(store, &pending)) {
        printf("[store] keys_ready present, authenticated, counter %u\n",
               (unsigned)pending.counter);
    } else {
        printf("[store] keys_ready absent\n");
    }
    printf("[store] production_active %s\n",
           m4q_store_production_active(store) ? "true" : "false");
    m4q_wipe(&pending, sizeof(pending));
}
