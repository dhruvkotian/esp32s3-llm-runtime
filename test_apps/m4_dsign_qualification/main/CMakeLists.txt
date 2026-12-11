# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 D_SIGN qualification application.

idf_component_register(
    SRCS
        "main.c"
        "m4q_console.c"
        "m4q_crypto.c"
        "m4q_efuse.c"
        "m4q_engine.c"
        "m4q_flash.c"
        "m4q_store.c"
    INCLUDE_DIRS
        "."
    REQUIRES
        m4_provisioning
        m4_dsign_qual
        bootloader_support
        nvs_flash
        efuse
        esp_hw_support
        esp_partition
        esp_driver_uart
        vfs
        mbedtls
        soc
)
