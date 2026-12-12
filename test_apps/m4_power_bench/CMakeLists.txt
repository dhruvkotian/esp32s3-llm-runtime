cmake_minimum_required(VERSION 3.16)

# H2 step 10 bench image: physical power interruption.
#
# This is a bench instrument, not the H2 qualification application. It never
# prints a qualification verdict and nothing it writes is a hardware
# acceptance result. It exists because a physical cut has to land inside a real
# NVS record write, which the operator cannot time by hand from the
# qualification suite.
#
# It shares the dedicated H2 partition table (NVS at 0x110000) and writes NVS
# namespaces only. It does not touch eFuse, the partition table, OTA or any key
# material. Restore the full-flash backup after the bench run.
set(IDF_TARGET "esp32s3")

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_state_port"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_provisioning"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_generation")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_power_bench)
