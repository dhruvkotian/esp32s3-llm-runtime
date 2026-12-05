cmake_minimum_required(VERSION 3.16)

# The repository root is the ESP-IDF component. This app uses Layer 1 plus the
# confidential loader; no Arduino header is included or linked.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../..")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(moe_stream_exec)
