// SPDX-License-Identifier: GPL-3.0-only
// Fake ROM CRC API for the host OTA-port probe.

#ifndef FAKE_ESP_ROM_CRC_H
#define FAKE_ESP_ROM_CRC_H

#include <stdint.h>

uint32_t esp_rom_crc32_le(uint32_t crc, uint8_t const *buf, uint32_t len);

#endif
