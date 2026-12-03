cmake_minimum_required(VERSION 3.16)

# The repository root is the ESP-IDF component. The example uses the same
# Layer 1 engine as the Arduino adapter, with no Arduino header in the build.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../..")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(idf_minimal)
