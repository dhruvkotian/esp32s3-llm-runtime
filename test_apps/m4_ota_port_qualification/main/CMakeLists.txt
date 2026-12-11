idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        m4_ota_port
        m4_provisioning
        app_update
        bootloader_support
        esp_partition
        efuse
)
