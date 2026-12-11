// SPDX-License-Identifier: GPL-3.0-only
// Read-only eFuse inspection and the two KEY2 qualification operations.
//
// The snapshot is the before-and-after evidence for every irreversible step.
// It reads only documented fields and never reads a protected key block. The
// KEY2 burn is the only eFuse write in this file and it is reached only from an
// explicitly confirmed command in main.c.

#ifndef M4Q_EFUSE_H
#define M4Q_EFUSE_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    uint8_t mac[6];
    bool secure_boot_en;
    uint32_t secure_version;
    uint8_t spi_boot_crypt_cnt;
    uint32_t wr_dis;
    uint32_t rd_dis;
    uint8_t purpose[6];
    bool block_unused[6];
    bool rd_dis_key2;
    bool wr_dis_key2;
    bool wr_dis_purpose2;
    bool rd_dis_key3;
    bool wr_dis_key3;
    bool wr_dis_purpose3;
    bool wr_dis_rd_dis;
} m4q_efuse_snapshot_t;

// Fill the snapshot. Any unreadable field is treated as set so a read failure
// cannot look like a blank, burnable state.
esp_err_t m4q_efuse_read_snapshot(m4q_efuse_snapshot_t *out);

void m4q_efuse_print_snapshot(const m4q_efuse_snapshot_t *snapshot);

bool m4q_efuse_key2_blank(const m4q_efuse_snapshot_t *snapshot);
bool m4q_efuse_key3_blank(const m4q_efuse_snapshot_t *snapshot);

// Burn the 32-byte qualification test root into KEY2 as HMAC_UP and verify the
// purpose and the three protection bits. This is irreversible. The caller must
// have armed the build and confirmed the board MAC.
esp_err_t m4q_efuse_provision_key2(const uint8_t key[32]);

// Burn the temporary DS HMAC key into KEY3 as purpose 7 and verify the purpose
// and all three protection bits. Irreversible.
esp_err_t m4q_efuse_provision_key3(const uint8_t key[32]);

// Burn WR_DIS.RD_DIS and verify it reads 1. Irreversible.
esp_err_t m4q_efuse_burn_rd_dis(void);

// Set only the missing KEY3 protection bits (read disable, write disable and
// purpose write disable) without touching the key or purpose. Irreversible.
esp_err_t m4q_efuse_protect_key3(void);

// Ask the HMAC peripheral for K_wrap, K_floor and K_state and compare them with
// the public known-answer values. Prints the computed values, which are not
// secret. Returns ESP_OK only when all three match.
esp_err_t m4q_efuse_hmac_kat(void);

#endif
