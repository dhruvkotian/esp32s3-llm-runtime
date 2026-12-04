idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        sdmmc
        fatfs
        esp_timer
        driver
        esp_common
        freertos
)
