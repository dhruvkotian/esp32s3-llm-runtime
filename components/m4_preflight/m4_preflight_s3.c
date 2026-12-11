// SPDX-License-Identifier: GPL-3.0-only
// ESP32-S3 read-only capture layer for the M4-I1 preflight.
//
// The only eFuse functions called here are esp_efuse_read_field_blob() and
// esp_efuse_read_block(). There is no write, batch-write, commit, protect or
// secure-version call in this file. check_m4_preflight.sh enforces that.
//
// A read-protected key block is never read. Its content is unknown, not zero,
// and the evaluator refuses to treat it as blank.

#include "m4_preflight.h"

#if !defined(ESP_PLATFORM)
#error "m4_preflight_s3.c is an ESP-IDF only source"
#endif

#include <string.h>

#include "esp_chip_info.h"
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_flash.h"
#include "esp_mac.h"
#include "hal/efuse_hal.h"

static const esp_efuse_desc_t **s_bit_desc[M4_BIT_COUNT] = {
#define M4_BIT_DESC(name) ESP_EFUSE_##name,
    M4_BIT_FACT_LIST(M4_BIT_DESC)
#undef M4_BIT_DESC
};

static const esp_efuse_desc_t **s_key_purpose[6] = {
    ESP_EFUSE_KEY_PURPOSE_0,
    ESP_EFUSE_KEY_PURPOSE_1,
    ESP_EFUSE_KEY_PURPOSE_2,
    ESP_EFUSE_KEY_PURPOSE_3,
    ESP_EFUSE_KEY_PURPOSE_4,
    ESP_EFUSE_KEY_PURPOSE_5,
};

static m4_fact_t fact(bool ok, uint32_t value)
{
    m4_fact_t f;

    f.ok = ok;
    f.value = ok ? value : 0;
    return f;
}

static void secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;

    while (len-- > 0) {
        *p++ = 0;
    }
}

static bool read_field(const esp_efuse_desc_t *field[], uint32_t *out)
{
    uint32_t value = 0;
    esp_err_t err;

    if (field == NULL || field[0] == NULL) {
        return false;
    }
    err = esp_efuse_read_field_blob(field, &value, field[0]->bit_count);
    if (err != ESP_OK) {
        return false;
    }
    *out = value;
    return true;
}

static void read_block(esp_efuse_block_t block, m4_fact_t *read_ok,
                       m4_fact_t *empty)
{
    uint8_t buf[32];
    bool blank = true;
    esp_err_t err;
    size_t i;

    memset(buf, 0, sizeof(buf));
    err = esp_efuse_read_block(block, buf, 0, sizeof(buf) * 8);
    if (err != ESP_OK) {
        *read_ok = fact(false, 0);
        *empty = fact(false, 0);
        return;
    }
    for (i = 0; i < sizeof(buf); i++) {
        if (buf[i] != 0) {
            blank = false;
        }
    }
    *read_ok = fact(true, 1);
    *empty = fact(true, blank ? 1 : 0);
    secure_zero(buf, sizeof(buf));
}

static bool protected_block(const m4_snapshot_t *s, m4_bit_id_t bit)
{
    return s->bits[bit].ok && s->bits[bit].value != 0;
}

void m4_preflight_capture(m4_snapshot_t *snapshot)
{
    esp_chip_info_t chip;
    uint32_t value;
    uint32_t lo = 0;
    uint32_t hi = 0;
    uint32_t wafer_major = 0;
    uint32_t blk_major = 0;
    uint32_t blk_minor = 0;
    uint32_t flash_size = 0;
    esp_err_t flash_err;
    int i;

    if (snapshot == NULL) {
        return;
    }
    memset(snapshot, 0, sizeof(*snapshot));

    esp_chip_info(&chip);
    snapshot->chip_model = fact(true, (uint32_t)chip.model);
    snapshot->chip_rev_major = fact(true, chip.revision / 100u);
    snapshot->chip_rev_minor = fact(true, chip.revision % 100u);

    if (read_field(ESP_EFUSE_WAFER_VERSION_MAJOR, &wafer_major) &&
        read_field(ESP_EFUSE_WAFER_VERSION_MINOR_LO, &lo) &&
        read_field(ESP_EFUSE_WAFER_VERSION_MINOR_HI, &hi)) {
        snapshot->wafer_major = fact(true, wafer_major);
        snapshot->wafer_minor = fact(true, lo | (hi << 3));
    } else {
        snapshot->wafer_major = fact(false, 0);
        snapshot->wafer_minor = fact(false, 0);
    }

    if (read_field(ESP_EFUSE_BLK_VERSION_MAJOR, &blk_major) &&
        read_field(ESP_EFUSE_BLK_VERSION_MINOR, &blk_minor)) {
        snapshot->blk_major = fact(true, blk_major);
        snapshot->blk_minor = fact(true, blk_minor);
    } else {
        snapshot->blk_major = fact(false, 0);
        snapshot->blk_minor = fact(false, 0);
    }

    flash_err = esp_flash_get_physical_size(NULL, &flash_size);
    snapshot->flash_size =
        fact(flash_err == ESP_OK && flash_size > 0, flash_size);

    if (read_field(ESP_EFUSE_SPI_BOOT_CRYPT_CNT, &value)) {
        snapshot->flash_crypt_cnt = fact(true, value);
    } else {
        snapshot->flash_crypt_cnt = fact(false, 0);
    }
    snapshot->flash_enc_enabled =
        fact(true, efuse_hal_flash_encryption_enabled() ? 1u : 0u);

    if (read_field(ESP_EFUSE_SECURE_VERSION, &value)) {
        snapshot->secure_version = fact(true, value);
    } else {
        snapshot->secure_version = fact(false, 0);
    }

    if (read_field(ESP_EFUSE_SOFT_DIS_JTAG, &value)) {
        snapshot->soft_dis_jtag = fact(true, value);
    } else {
        snapshot->soft_dis_jtag = fact(false, 0);
    }

    for (i = 0; i < M4_BIT_COUNT; i++) {
        if (read_field(s_bit_desc[i], &value)) {
            snapshot->bits[i] = fact(true, value);
        } else {
            snapshot->bits[i] = fact(false, 0);
        }
    }

    for (i = 0; i < 6; i++) {
        if (read_field(s_key_purpose[i], &value)) {
            snapshot->key_purpose[i] = fact(true, value);
        } else {
            snapshot->key_purpose[i] = fact(false, 0);
        }

        snapshot->key_read_ok[i] = fact(false, 0);
        snapshot->key_empty[i] = fact(false, 0);
        if (protected_block(snapshot,
                            (m4_bit_id_t)(M4_BIT_RD_DIS_BLOCK_KEY0 + i))) {
            continue;
        }
        read_block((esp_efuse_block_t)(EFUSE_BLK_KEY0 + i),
                   &snapshot->key_read_ok[i], &snapshot->key_empty[i]);
    }

    snapshot->block_read_ok[M4_BLOCK_USR_DATA] = fact(false, 0);
    snapshot->block_empty[M4_BLOCK_USR_DATA] = fact(false, 0);
    read_block(EFUSE_BLK_USER_DATA,
               &snapshot->block_read_ok[M4_BLOCK_USR_DATA],
               &snapshot->block_empty[M4_BLOCK_USR_DATA]);

    snapshot->block_read_ok[M4_BLOCK_SYS_DATA2] = fact(false, 0);
    snapshot->block_empty[M4_BLOCK_SYS_DATA2] = fact(false, 0);
    if (!protected_block(snapshot, M4_BIT_RD_DIS_BLOCK_SYS_DATA2)) {
        read_block(EFUSE_BLK_SYS_DATA_PART2,
                   &snapshot->block_read_ok[M4_BLOCK_SYS_DATA2],
                   &snapshot->block_empty[M4_BLOCK_SYS_DATA2]);
    }

    if (esp_read_mac(snapshot->mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snapshot->mac_ok = true;
    }
}
