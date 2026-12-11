cmake_minimum_required(VERSION 3.16)

# H3 qualification application for the read-only OTA observation port.
#
# Unlike test_apps/m4_ota_port, this application runs on a board. It reads the
# live otadata pair, both app descriptors and both images, prints the observed
# bank and the pure-model boot decision, and classifies the observed case. It
# never writes flash, never selects a boot partition and never marks an image
# valid.
#
# The partition layout in partitions.csv is a dedicated test layout with
# otadata, ota_0 and ota_1. It is not the frozen Candidate A layout.
set(IDF_TARGET "esp32s3")

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_ota_port"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_provisioning"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_generation")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_ota_port_qualification)
