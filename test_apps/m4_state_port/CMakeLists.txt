cmake_minimum_required(VERSION 3.16)

# Compile check for the provisioning-state NVS port. This project does not run
# on a board. It builds the port and the pure state core for the ESP32-S3 so a
# host regression cannot silently break the device mapping.
set(IDF_TARGET "esp32s3")

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_state_port"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_provisioning"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_generation")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_state_port)
