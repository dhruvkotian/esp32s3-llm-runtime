# SPDX-License-Identifier: GPL-3.0-only
# Qualification-only D_SIGN device adapter.
#
# This component is the ESP-IDF mapping of the pure D_SIGN operations table
# onto the eFuse and DS peripherals. It is not a production provisioning
# path. The irreversible operations stay disabled unless the build defines
# M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1 and the caller also authorises one run.

idf_component_register(
    SRCS
        "m4_dsign_device.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        m4_provisioning
        bootloader_support
        efuse
        esp_hw_support
        mbedtls
        esp_partition
        heap
        soc
)
