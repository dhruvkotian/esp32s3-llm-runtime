// SPDX-License-Identifier: GPL-3.0-only
// Fake app descriptor for the host OTA-port probe.

#ifndef FAKE_ESP_APP_DESC_H
#define FAKE_ESP_APP_DESC_H

#include <stdint.h>

#define ESP_APP_DESC_MAGIC_WORD 0xABCD5432u

typedef struct {
    uint32_t magic_word;
    uint32_t secure_version;
    char version[32];
} esp_app_desc_t;

#endif
