// SPDX-License-Identifier: GPL-3.0-only
// Fake OTA data structures for the host OTA-port probe.

#ifndef FAKE_ESP_FLASH_PARTITIONS_H
#define FAKE_ESP_FLASH_PARTITIONS_H

#include <stdint.h>

typedef struct {
    uint32_t ota_seq;
    uint8_t seq_label[20];
    uint32_t ota_state;
    uint32_t crc;
} esp_ota_select_entry_t;

typedef struct {
    uint32_t offset;
    uint32_t size;
} esp_partition_pos_t;

#endif
