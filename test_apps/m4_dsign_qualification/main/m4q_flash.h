// SPDX-License-Identifier: GPL-3.0-only
// m4ds and m4keys partition access for the qualification app.
//
// Both partitions must be data/undefined, exactly 4096 bytes, encrypted and
// not read-only. The m4ds record is esp_ds_data_t (1604 bytes) plus zero
// padding to 1616; the tail stays physically erased. The m4keys record is the
// sealed D_UNWRAP blob from docs/M4-PROVISIONING.md section 3.4.1.

#ifndef M4Q_FLASH_H
#define M4Q_FLASH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define M4Q_DS_RECORD_BYTES 1604u
#define M4Q_DS_STORED_BYTES 1616u
#define M4Q_PARTITION_BYTES 4096u
#define M4Q_UNWRAP_PARTITION_LABEL "m4keys"

// Validate and return the m4ds partition. NULL when the identity is wrong,
// including when flash encryption is off and the flag therefore reads false.
const void *m4q_flash_m4ds(void);
const void *m4q_flash_m4keys(void);

const char *m4q_flash_partition_error(void);

bool m4q_flash_write_ds(const uint8_t record[M4Q_DS_RECORD_BYTES]);
bool m4q_flash_read_ds(uint8_t record[M4Q_DS_RECORD_BYTES],
                       uint8_t stored[M4Q_DS_STORED_BYTES]);
bool m4q_flash_erase_ds(void);

// Generate D_UNWRAP, seal it under K_wrap, write m4keys, read it back and
// unseal once. The plaintext private key never leaves RAM.
bool m4q_flash_seal_unwrap(void);

#endif
