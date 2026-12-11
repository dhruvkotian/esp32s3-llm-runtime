cmake_minimum_required(VERSION 3.16)

# Hardware entropy probe for the ESP32-S3. This is a disarmed test app: it
# enables no secure boot, writes no eFuse, and touches no flash partition. It
# only exercises the bootloader entropy window and the esp_fill_random path.
set(IDF_TARGET "esp32s3")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_entropy_probe)
