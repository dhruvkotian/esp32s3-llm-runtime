cmake_minimum_required(VERSION 3.16)

# Compile check for the qualification-only D_SIGN adapter. This project does
# not run on a board. It builds the adapter and the pure core for the ESP32-S3
# so a host regression cannot silently break the device mapping.
set(IDF_TARGET "esp32s3")

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_dsign_qual"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_provisioning"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_generation")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_dsign_device)
