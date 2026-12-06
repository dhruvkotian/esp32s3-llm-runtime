cmake_minimum_required(VERSION 3.16)

# The repository root is the ESP-IDF component. This app uses Layer 1 plus the
# confidential loader; no Arduino header is included or linked.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../..")

# The defaults are the synthetic M3 fixture. Pass a different pair and package
# pair to run the same acceptance path against a real artifact without editing
# the source:
#   idf.py -DMOE_ACCEPT_M8=/sdcard/real/base.m8 ...
set(MOE_ACCEPT_M8 "/sdcard/m3/base.m8" CACHE STRING "resident model path")
set(MOE_ACCEPT_MOE "/sdcard/m3/base.moe" CACHE STRING "MoE sidecar path")
set(MOE_ACCEPT_PKG_A "/sdcard/m3/pkg8k" CACHE STRING "first package directory")
set(MOE_ACCEPT_PKG_B "/sdcard/m3/pkg4k" CACHE STRING "second package directory")
set(MOE_ACCEPT_PKG_C "" CACHE STRING "optional third package directory")
set(MOE_ACCEPT_TILE_C 16384 CACHE STRING "tile size of the third package")
set(MOE_ACCEPT_TOKENS 16 CACHE STRING "greedy tokens per configuration")
set(MOE_ROUTING_STUDY 0 CACHE STRING "run the multi-prompt routing study")
set(MOE_STUDY_TOKENS 32 CACHE STRING "greedy tokens per study prompt")

add_compile_definitions(
    MOE_ACCEPT_M8="${MOE_ACCEPT_M8}"
    MOE_ACCEPT_MOE="${MOE_ACCEPT_MOE}"
    MOE_ACCEPT_PKG_A="${MOE_ACCEPT_PKG_A}"
    MOE_ACCEPT_PKG_B="${MOE_ACCEPT_PKG_B}"
    MOE_ACCEPT_TOKENS=${MOE_ACCEPT_TOKENS}
    MOE_ROUTING_STUDY=${MOE_ROUTING_STUDY}
    MOE_STUDY_TOKENS=${MOE_STUDY_TOKENS})

if(MOE_ACCEPT_PKG_C)
    add_compile_definitions(
        MOE_ACCEPT_PKG_C="${MOE_ACCEPT_PKG_C}"
        MOE_ACCEPT_TILE_C=${MOE_ACCEPT_TILE_C})
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(moe_stream_exec)
