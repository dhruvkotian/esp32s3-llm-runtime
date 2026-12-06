cmake_minimum_required(VERSION 3.16)

# The repository root is the ESP-IDF component. This app builds the component
# with the measurement-only stage profiler enabled.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../..")

set(ABLATION_M8 "/sdcard/m3/base.m8" CACHE STRING "resident model path")
set(ABLATION_MOE "/sdcard/m3/base.moe" CACHE STRING "MoE sidecar path")
set(ABLATION_PKG_A "/sdcard/m3/pkg8k" CACHE STRING "first package directory")
set(ABLATION_PKG_B "/sdcard/m3/pkg4k" CACHE STRING "second package directory")
set(ABLATION_PROFILE 1 CACHE STRING "compile the profiler; 0 is the overhead control")
set(ABLATION_FILE_PAYLOAD 0 CACHE STRING "read payload.bin per tile instead of loading it to PSRAM")

if(ABLATION_PROFILE)
    add_compile_definitions(RT_SEC_PROFILE=1)
endif()
add_compile_definitions(ABLATION_M8="${ABLATION_M8}")
add_compile_definitions(ABLATION_MOE="${ABLATION_MOE}")
add_compile_definitions(ABLATION_PKG_A="${ABLATION_PKG_A}")
add_compile_definitions(ABLATION_PKG_B="${ABLATION_PKG_B}")
add_compile_definitions(ABLATION_FILE_PAYLOAD=${ABLATION_FILE_PAYLOAD})

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(moe_ablation)
