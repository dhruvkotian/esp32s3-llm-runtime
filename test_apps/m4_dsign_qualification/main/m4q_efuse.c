// SPDX-License-Identifier: GPL-3.0-only
// Read-only eFuse inspection and the KEY2 qualification operations.

#include "m4q_efuse.h"

#include <stdio.h>
#include <string.h>

#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_hmac.h"
#include "esp_mac.h"

#include "m4q_console.h"
#include "m4q_test_key.h"

static const esp_efuse_desc_t **purpose_fields[6] = {
    ESP_EFUSE_KEY_PURPOSE_0, ESP_EFUSE_KEY_PURPOSE_1,
    ESP_EFUSE_KEY_PURPOSE_2, ESP_EFUSE_KEY_PURPOSE_3,
    ESP_EFUSE_KEY_PURPOSE_4, ESP_EFUSE_KEY_PURPOSE_5,
};

static esp_efuse_block_t key_block(unsigned index)
{
    return (esp_efuse_block_t)((int)EFUSE_BLK_KEY0 + (int)index);
}

static bool read_u32(const esp_efuse_desc_t *field[], unsigned bits,
                     uint32_t *out)
{
    uint32_t value = 0;
    (void)bits;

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

static bool read_bit(const esp_efuse_desc_t *field[], bool *out)
{
    uint32_t value = 0;

    if (!read_u32(field, 1u, &value)) {
        return false;
    }
    *out = value != 0u;
    return true;
}

esp_err_t m4q_efuse_read_snapshot(m4q_efuse_snapshot_t *out)
{
    m4q_efuse_snapshot_t s;
    uint32_t crypt_cnt = 0;

    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(&s, 0, sizeof(s));

    // A failed read is reported as set. That is the fail-closed direction: a
    // blank-looking snapshot must never authorise a burn.
    if (esp_read_mac(s.mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        return ESP_FAIL;
    }
    if (!read_bit(ESP_EFUSE_SECURE_BOOT_EN, &s.secure_boot_en) ||
        !read_u32(ESP_EFUSE_SECURE_VERSION, 16u, &s.secure_version) ||
        !read_u32(ESP_EFUSE_SPI_BOOT_CRYPT_CNT, 3u, &crypt_cnt) ||
        !read_u32(ESP_EFUSE_WR_DIS, 32u, &s.wr_dis) ||
        !read_u32(ESP_EFUSE_RD_DIS, 32u, &s.rd_dis) ||
        !read_bit(ESP_EFUSE_RD_DIS_BLOCK_KEY2, &s.rd_dis_key2) ||
        !read_bit(ESP_EFUSE_WR_DIS_BLOCK_KEY2, &s.wr_dis_key2) ||
        !read_bit(ESP_EFUSE_WR_DIS_KEY_PURPOSE_2, &s.wr_dis_purpose2) ||
        !read_bit(ESP_EFUSE_RD_DIS_BLOCK_KEY3, &s.rd_dis_key3) ||
        !read_bit(ESP_EFUSE_WR_DIS_BLOCK_KEY3, &s.wr_dis_key3) ||
        !read_bit(ESP_EFUSE_WR_DIS_KEY_PURPOSE_3, &s.wr_dis_purpose3) ||
        !read_bit(ESP_EFUSE_WR_DIS_RD_DIS, &s.wr_dis_rd_dis)) {
        return ESP_FAIL;
    }
    for (unsigned i = 0; i < 6u; i++) {
        uint32_t purpose = 0xffu;
        if (!read_u32(purpose_fields[i], 4u, &purpose)) {
            s.purpose[i] = 0xffu;
        } else {
            s.purpose[i] = (uint8_t)purpose;
        }
        s.block_unused[i] = esp_efuse_key_block_unused(key_block(i));
    }

    s.spi_boot_crypt_cnt = (uint8_t)(crypt_cnt & 0x07u);
    s.secure_version &= 0xffffu;
    *out = s;
    return ESP_OK;
}

void m4q_efuse_print_snapshot(const m4q_efuse_snapshot_t *s)
{
    if (s == NULL) {
        return;
    }
    m4q_console_print_mac("[efuse] MAC                ", s->mac);
    printf("[efuse] SECURE_BOOT_EN       %u\n", s->secure_boot_en ? 1u : 0u);
    printf("[efuse] SECURE_VERSION       %u\n", (unsigned)s->secure_version);
    printf("[efuse] SPI_BOOT_CRYPT_CNT   %u\n", (unsigned)s->spi_boot_crypt_cnt);
    printf("[efuse] WR_DIS               0x%08x\n", (unsigned)s->wr_dis);
    printf("[efuse] RD_DIS               0x%08x\n", (unsigned)s->rd_dis);
    printf("[efuse] KEY_PURPOSE         ");
    for (unsigned i = 0; i < 6u; i++) {
        printf(" %u", (unsigned)s->purpose[i]);
    }
    printf("\n");
    printf("[efuse] BLOCK_KEY unused    ");
    for (unsigned i = 0; i < 6u; i++) {
        printf(" %u", s->block_unused[i] ? 1u : 0u);
    }
    printf("\n");
    printf("[efuse] KEY2 rd=%u wr=%u purpose_wr=%u\n",
           s->rd_dis_key2 ? 1u : 0u, s->wr_dis_key2 ? 1u : 0u,
           s->wr_dis_purpose2 ? 1u : 0u);
    printf("[efuse] KEY3 rd=%u wr=%u purpose_wr=%u\n",
           s->rd_dis_key3 ? 1u : 0u, s->wr_dis_key3 ? 1u : 0u,
           s->wr_dis_purpose3 ? 1u : 0u);
    printf("[efuse] WR_DIS.RD_DIS       %u\n", s->wr_dis_rd_dis ? 1u : 0u);
}

bool m4q_efuse_key2_blank(const m4q_efuse_snapshot_t *s)
{
    return s != NULL && s->block_unused[2] && s->purpose[2] == 0u &&
           !s->rd_dis_key2 && !s->wr_dis_key2 && !s->wr_dis_purpose2;
}

bool m4q_efuse_key3_blank(const m4q_efuse_snapshot_t *s)
{
    return s != NULL && s->block_unused[3] && s->purpose[3] == 0u &&
           !s->rd_dis_key3 && !s->wr_dis_key3 && !s->wr_dis_purpose3;
}

esp_err_t m4q_efuse_provision_key2(const uint8_t key[32])
{
    esp_err_t err;
    m4q_efuse_snapshot_t after;

    if (key == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_efuse_key_block_unused(EFUSE_BLK_KEY2)) {
        return ESP_ERR_INVALID_STATE;
    }
    err = esp_efuse_write_key(EFUSE_BLK_KEY2, ESP_EFUSE_KEY_PURPOSE_HMAC_UP,
                              key, 32u);
    if (err != ESP_OK) {
        return err;
    }
    // The API batches the key, the purpose and the protection bits. Verify all
    // of them from a fresh read rather than trusting the return value alone.
    err = m4q_efuse_read_snapshot(&after);
    if (err != ESP_OK) {
        return err;
    }
    if (after.purpose[2] != (uint8_t)ESP_EFUSE_KEY_PURPOSE_HMAC_UP ||
        !after.rd_dis_key2 || !after.wr_dis_key2 || !after.wr_dis_purpose2 ||
        after.block_unused[2]) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t m4q_efuse_provision_key3(const uint8_t key[32])
{
    esp_err_t err;
    m4q_efuse_snapshot_t after;

    if (key == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_efuse_key_block_unused(EFUSE_BLK_KEY3)) {
        return ESP_ERR_INVALID_STATE;
    }
    err = esp_efuse_write_key(
        EFUSE_BLK_KEY3, ESP_EFUSE_KEY_PURPOSE_HMAC_DOWN_DIGITAL_SIGNATURE, key,
        32u);
    if (err != ESP_OK) {
        return err;
    }
    err = m4q_efuse_read_snapshot(&after);
    if (err != ESP_OK) {
        return err;
    }
    if (after.purpose[3] != 7u || !after.rd_dis_key3 ||
        !after.wr_dis_key3 || !after.wr_dis_purpose3 ||
        after.block_unused[3]) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

typedef struct {
    const char *name;
    const uint8_t *label;
    size_t label_len;
    const uint8_t *want;
} kat_case_t;

esp_err_t m4q_efuse_burn_rd_dis(void)
{
    m4q_efuse_snapshot_t after;

    if (esp_efuse_write_field_bit(ESP_EFUSE_WR_DIS_RD_DIS) != ESP_OK) {
        return ESP_FAIL;
    }
    if (m4q_efuse_read_snapshot(&after) != ESP_OK || !after.wr_dis_rd_dis) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t set_bit_if_clear(const esp_efuse_desc_t *field[])
{
    uint32_t value = 0;

    if (!read_u32(field, 1u, &value)) {
        return ESP_FAIL;
    }
    if (value != 0u) {
        return ESP_OK;
    }
    return esp_efuse_write_field_bit(field);
}

esp_err_t m4q_efuse_protect_key3(void)
{
    m4q_efuse_snapshot_t after;

    if (set_bit_if_clear(ESP_EFUSE_RD_DIS_BLOCK_KEY3) != ESP_OK ||
        set_bit_if_clear(ESP_EFUSE_WR_DIS_BLOCK_KEY3) != ESP_OK ||
        set_bit_if_clear(ESP_EFUSE_WR_DIS_KEY_PURPOSE_3) != ESP_OK) {
        return ESP_FAIL;
    }
    if (m4q_efuse_read_snapshot(&after) != ESP_OK ||
        !after.rd_dis_key3 || !after.wr_dis_key3 ||
        !after.wr_dis_purpose3) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t m4q_efuse_hmac_kat(void)
{
    static const kat_case_t cases[3] = {
        {"K_wrap", (const uint8_t *)M4Q_LABEL_UNWRAP, M4Q_LABEL_UNWRAP_LEN,
         M4Q_KAT_UNWRAP},
        {"K_floor", (const uint8_t *)M4Q_LABEL_FLOOR, M4Q_LABEL_FLOOR_LEN,
         M4Q_KAT_FLOOR},
        {"K_state", (const uint8_t *)M4Q_LABEL_STATE, M4Q_LABEL_STATE_LEN,
         M4Q_KAT_STATE},
    };
    uint8_t out[3][32];
    bool ok = true;

    memset(out, 0, sizeof(out));
    for (unsigned i = 0; i < 3u; i++) {
        esp_err_t err = esp_hmac_calculate(HMAC_KEY2, cases[i].label,
                                           cases[i].label_len, out[i]);
        bool match = err == ESP_OK &&
                     memcmp(out[i], cases[i].want, 32u) == 0;
        char label[32];
        snprintf(label, sizeof(label), "[hmac] %-8s ", cases[i].name);
        m4q_console_print_hex(label, out[i], 32u);
        printf("[hmac] %-8s %s\n", cases[i].name, match ? "MATCH" : "MISMATCH");
        if (!match) {
            ok = false;
        }
    }
    if (ok && (memcmp(out[0], out[1], 32u) == 0 ||
               memcmp(out[0], out[2], 32u) == 0 ||
               memcmp(out[1], out[2], 32u) == 0)) {
        printf("[hmac] domain separation FAILED\n");
        ok = false;
    }
    memset(out, 0, sizeof(out));
    return ok ? ESP_OK : ESP_FAIL;
}
