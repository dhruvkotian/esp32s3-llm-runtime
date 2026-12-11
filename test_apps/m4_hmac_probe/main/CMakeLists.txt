idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        m4_provisioning
        esp_hw_support
        mbedtls
)
