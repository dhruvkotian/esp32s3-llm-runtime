// SPDX-License-Identifier: GPL-3.0-only
// Read-only eFuse facts inspected by the M4-I1 preflight.
//
// The single-bit list is shared by the host evaluator, the ESP32-S3 capture
// layer and the manifest schema. Adding a field here adds it to all three, so
// a new inspection cannot be forgotten in one place.
//
// The names are the Espressif field names from
// components/efuse/esp32s3/esp_efuse_table.csv. The capture layer prefixes them
// with ESP_EFUSE_ and the manifest keys with "bit.".

#ifndef M4_PREFLIGHT_FACTS_H
#define M4_PREFLIGHT_FACTS_H

#include <stdbool.h>
#include <stdint.h>

#define M4_BIT_FACT_LIST(X)                    \
    X(WR_DIS_RD_DIS)                           \
    X(WR_DIS_DIS_ICACHE)                       \
    X(WR_DIS_SPI_BOOT_CRYPT_CNT)               \
    X(WR_DIS_SECURE_BOOT_EN)                   \
    X(WR_DIS_SECURE_BOOT_KEY_REVOKE0)          \
    X(WR_DIS_SECURE_BOOT_KEY_REVOKE1)          \
    X(WR_DIS_SECURE_BOOT_KEY_REVOKE2)          \
    X(WR_DIS_KEY_PURPOSE_0)                    \
    X(WR_DIS_KEY_PURPOSE_1)                    \
    X(WR_DIS_KEY_PURPOSE_2)                    \
    X(WR_DIS_KEY_PURPOSE_3)                    \
    X(WR_DIS_KEY_PURPOSE_4)                    \
    X(WR_DIS_KEY_PURPOSE_5)                    \
    X(WR_DIS_SECURE_VERSION)                   \
    X(WR_DIS_DIS_USB_OTG_DOWNLOAD_MODE)        \
    X(WR_DIS_BLOCK_USR_DATA)                   \
    X(WR_DIS_BLOCK_KEY0)                       \
    X(WR_DIS_BLOCK_KEY1)                       \
    X(WR_DIS_BLOCK_KEY2)                       \
    X(WR_DIS_BLOCK_KEY3)                       \
    X(WR_DIS_BLOCK_KEY4)                       \
    X(WR_DIS_BLOCK_KEY5)                       \
    X(WR_DIS_BLOCK_SYS_DATA2)                  \
    X(RD_DIS_BLOCK_KEY0)                       \
    X(RD_DIS_BLOCK_KEY1)                       \
    X(RD_DIS_BLOCK_KEY2)                       \
    X(RD_DIS_BLOCK_KEY3)                       \
    X(RD_DIS_BLOCK_KEY4)                       \
    X(RD_DIS_BLOCK_KEY5)                       \
    X(RD_DIS_BLOCK_SYS_DATA2)                  \
    X(SECURE_BOOT_EN)                          \
    X(SECURE_BOOT_KEY_REVOKE0)                 \
    X(SECURE_BOOT_KEY_REVOKE1)                 \
    X(SECURE_BOOT_KEY_REVOKE2)                 \
    X(DIS_ICACHE)                              \
    X(DIS_DCACHE)                              \
    X(DIS_DOWNLOAD_ICACHE)                     \
    X(DIS_DOWNLOAD_DCACHE)                     \
    X(DIS_FORCE_DOWNLOAD)                      \
    X(DIS_USB_OTG)                             \
    X(DIS_TWAI)                                \
    X(DIS_APP_CPU)                             \
    X(DIS_PAD_JTAG)                            \
    X(DIS_DOWNLOAD_MANUAL_ENCRYPT)             \
    X(DIS_USB_JTAG)                            \
    X(DIS_USB_SERIAL_JTAG)                     \
    X(STRAP_JTAG_SEL)                          \
    X(USB_PHY_SEL)                             \
    X(DIS_DOWNLOAD_MODE)                       \
    X(DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE)       \
    X(DIS_USB_OTG_DOWNLOAD_MODE)               \
    X(DIS_DIRECT_BOOT)

typedef enum {
#define M4_BIT_ENUM(name) M4_BIT_##name,
    M4_BIT_FACT_LIST(M4_BIT_ENUM)
#undef M4_BIT_ENUM
    M4_BIT_COUNT
} m4_bit_id_t;

typedef enum {
    M4_BLOCK_USR_DATA = 0,
    M4_BLOCK_SYS_DATA2 = 1,
    M4_BLOCK_COUNT
} m4_block_id_t;

extern const char *const m4_bit_names[M4_BIT_COUNT];
extern const char *const m4_block_names[M4_BLOCK_COUNT];

#endif
