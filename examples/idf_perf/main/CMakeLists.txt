idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp32s3-llm-runtime
        sdmmc
        fatfs
        esp_timer
        driver
        esp_common
        esp_psram
        heap
        freertos
)
