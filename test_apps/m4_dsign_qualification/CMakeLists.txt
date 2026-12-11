cmake_minimum_required(VERSION 3.16)

# M4-I3 qualification application for the D_SIGN hardware pilot.
#
# This is a runnable ESP-IDF application, not the compile-only adapter check in
# test_apps/m4_dsign_device. It stays disarmed by default: the irreversible
# interlock macro is 0 unless the build is configured with
# -DM4Q_ALLOW_IRREVERSIBLE=ON. The default build can inspect and validate the
# board but cannot burn an eFuse.
#
# The application is deliberately separate from the frozen software milestone.
# It links the committed adapter and pure core without changing them.

set(IDF_TARGET "esp32s3")

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_dsign_qual"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_provisioning"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_generation"
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_dsign_qualification)

# The adapter reads this macro at compile time. Set it for every component so
# the committed adapter sees the same value as the application. The default is
# 0, which makes m4_dsign_device_authorize() return ESP_ERR_NOT_SUPPORTED and
# every irreversible operation refuse before it reaches an eFuse or partition.
if(M4Q_ALLOW_IRREVERSIBLE)
    idf_build_set_property(COMPILE_DEFINITIONS
        "M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1;M4Q_ALLOW_IRREVERSIBLE=1" APPEND)
    message(STATUS "M4 qualification: ARMED build, irreversible operations allowed")
else()
    idf_build_set_property(COMPILE_DEFINITIONS
        "M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=0;M4Q_ALLOW_IRREVERSIBLE=0" APPEND)
    message(STATUS "M4 qualification: DISARMED build, no irreversible operation")
endif()
