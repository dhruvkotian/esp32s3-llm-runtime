cmake_minimum_required(VERSION 3.16)

# H2 qualification application for the provisioning-state NVS port.
#
# Unlike test_apps/m4_state_port, this application runs on a board: it opens
# the real NVS partition, writes and commits the two authenticated state
# records, reads them back, corrupts them deliberately in a test-only step, and
# reboots once to prove durability across a reset.
#
# It writes NVS only. It does not touch eFuse, the partition table, OTA or any
# key material.
set(IDF_TARGET "esp32s3")

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_state_port"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_provisioning"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_generation")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_state_port_qualification)
