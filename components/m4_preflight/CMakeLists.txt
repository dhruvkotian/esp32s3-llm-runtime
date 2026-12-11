# SPDX-License-Identifier: GPL-3.0-only
# Read-only M4-I1 preflight component. It has no provisioning code and no
# eFuse write path.

idf_component_register(
    SRCS
        "m4_preflight_manifest.c"
        "m4_preflight_schema.c"
        "m4_preflight_eval.c"
        "m4_preflight_s3.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        efuse
        esp_hw_support
        spi_flash
        hal
)
