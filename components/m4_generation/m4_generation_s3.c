// SPDX-License-Identifier: GPL-3.0-only
// M4-I2 ESP32-S3 read-only generation adapter.
//
// The only eFuse API called here is esp_efuse_read_field_blob(). There is no
// write, batch-write, commit, protect or update_secure_version call. The
// advancement entry point is deliberately a stub so the milestone cannot burn
// the anchor by accident. host/check_m4_generation.sh enforces both facts.

#include "m4_generation_s3.h"

#if !defined(ESP_PLATFORM)
#error "m4_generation_s3.c is an ESP-IDF only source"
#endif

#include <string.h>

#include "esp_efuse.h"
#include "esp_efuse_table.h"

esp_err_t m4_gen_s3_read_secure_version(uint16_t *raw)
{
    uint32_t value = 0;
    esp_err_t err;

    if (raw == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    err = esp_efuse_read_field_blob(ESP_EFUSE_SECURE_VERSION, &value,
                                    M4_SECURE_VERSION_BITS);
    if (err != ESP_OK) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *raw = (uint16_t)(value & 0xffffu);
    return ESP_OK;
}

esp_err_t m4_gen_s3_read_anchor(m4_anchor_t *anchor)
{
    uint16_t raw = 0;
    esp_err_t err;

    if (anchor == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    err = m4_gen_s3_read_secure_version(&raw);
    if (err != ESP_OK) {
        memset(anchor, 0, sizeof(*anchor));
        return err;
    }
    m4_anchor_decode(raw, anchor);
    return ESP_OK;
}

bool m4_gen_s3_advance_enabled(void)
{
    return false;
}

esp_err_t m4_gen_s3_advance_secure_version(unsigned target_generation)
{
    // Reject out-of-range targets before anything else, even though the whole
    // operation is disabled. This keeps the 0..16 guard at the burn boundary.
    if (target_generation > M4_MAX_GENERATION) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)m4_gen_s3_advance_enabled();
    return ESP_ERR_NOT_SUPPORTED;
}
