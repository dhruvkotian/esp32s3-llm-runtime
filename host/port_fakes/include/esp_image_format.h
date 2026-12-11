// SPDX-License-Identifier: GPL-3.0-only
// Fake image-verification API for the host OTA-port probe.

#ifndef FAKE_ESP_IMAGE_FORMAT_H
#define FAKE_ESP_IMAGE_FORMAT_H

#include <stdint.h>

#include "esp_err.h"
#include "esp_flash_partitions.h"

typedef enum {
    ESP_IMAGE_VERIFY = 0,
    ESP_IMAGE_VERIFY_SILENT = 1,
} esp_image_load_mode_t;

typedef struct {
    uint32_t image_len;
} esp_image_metadata_t;

esp_err_t esp_image_verify(esp_image_load_mode_t mode,
                           const esp_partition_pos_t *part,
                           esp_image_metadata_t *data);

#endif
