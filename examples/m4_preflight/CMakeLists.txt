cmake_minimum_required(VERSION 3.16)

# The example links only the read-only inspector. The runtime component at the
# repository root is deliberately not on the component path, so it cannot be
# linked into the preflight by accident.
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_preflight)
