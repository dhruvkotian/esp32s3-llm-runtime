# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 read-only OTA observation port.
#
# Fills the pure m4_ota_model.c bank from the live partition table, otadata and
# app descriptors. It reads flash and never writes it, never selects a boot
# partition and never touches eFuse. The Option A transition stays in the pure
# model and stays BLOCKED.

idf_component_register(
    SRCS
        "m4_ota_port.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        m4_provisioning
        app_update
        bootloader_support
        esp_partition
        esp_app_format
        esp_rom
)
