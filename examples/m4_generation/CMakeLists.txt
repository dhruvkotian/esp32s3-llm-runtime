cmake_minimum_required(VERSION 3.16)

# Only the read-only generation component is on the path. The runtime component
# at the repository root is deliberately not linked into this inspector.
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_generation)
