// SPDX-License-Identifier: GPL-3.0-only
// Authenticated persistent store for the D_SIGN qualification sequence.
//
// Every durable record is sealed with K_state = HMAC-SHA256(KEY2,
// "m4/provisioning-state/v1") through the HMAC peripheral. The records contain
// hashes, a counter and public material; there is no private key and no DS
// HMAC key in NVS. Authentication, not confidentiality, is the property this
// store provides.

#ifndef M4Q_STORE_H
#define M4Q_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "nvs.h"

#include "m4_dsign.h"
#include "m4_dsign_device.h"

typedef struct {
    nvs_handle_t nvs;
    bool open;
    bool kstate_ready;
    uint8_t state_key[32];
    m4_dsign_device_store_t ops;
} m4q_store_t;

esp_err_t m4q_store_init(m4q_store_t *store);
void m4q_store_deinit(m4q_store_t *store);

bool m4q_store_kstate_ready(const m4q_store_t *store);
const m4_dsign_device_store_t *m4q_store_ops(m4q_store_t *store);

bool m4q_store_read_pending(m4q_store_t *store, m4_dsign_pending_t *pending);
bool m4q_store_verify_pending(m4q_store_t *store,
                              const m4_dsign_pending_t *pending);
bool m4q_store_write_pending(m4q_store_t *store,
                             const m4_dsign_pending_t *pending,
                             const uint8_t *pem, size_t pem_len);
bool m4q_store_read_ready(m4q_store_t *store, m4_dsign_pending_t *ready);
bool m4q_store_write_ready(m4q_store_t *store,
                           const m4_dsign_pending_t *pending);
bool m4q_store_read_fault(m4q_store_t *store);
bool m4q_store_write_fault(m4q_store_t *store,
                           const m4_dsign_result_t *result);
bool m4q_store_read_public_pem(m4q_store_t *store, uint8_t *out, size_t cap,
                               size_t *len);
bool m4q_store_next_chain(m4q_store_t *store, uint32_t *counter,
                          uint8_t prev_hash[M4_DSIGN_HASH_BYTES]);
bool m4q_store_production_active(m4q_store_t *store);
bool m4q_store_seal_unwrap(m4q_store_t *store);
bool m4q_store_erase_attempt(m4q_store_t *store);

void m4q_store_print_state(m4q_store_t *store);

#endif
