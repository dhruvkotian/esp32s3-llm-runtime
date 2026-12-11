// SPDX-License-Identifier: GPL-3.0-only
// Fake HMAC peripheral API for the host state-port probe.
//
// The fake records the key id and the exact message bytes so the probe can
// assert the domain separation and length the port actually uses.

#ifndef FAKE_ESP_HMAC_H
#define FAKE_ESP_HMAC_H

#include <stdint.h>

#include "esp_err.h"

typedef enum {
    HMAC_KEY0 = 0,
    HMAC_KEY1,
    HMAC_KEY2,
    HMAC_KEY3,
    HMAC_KEY4,
    HMAC_KEY5,
    HMAC_KEY_MAX
} hmac_key_id_t;

esp_err_t esp_hmac_calculate(hmac_key_id_t key_id, const uint8_t *message,
                             int message_len, uint8_t *result);

#endif
