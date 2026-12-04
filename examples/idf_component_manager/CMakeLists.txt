cmake_minimum_required(VERSION 3.16)

# A standalone project that installs the runtime from the ESP Component
# Registry. main/idf_component.yml is the only place the component is named;
# the Component Manager adds it to the build and puts rt_core.h on the include
# path. There is no EXTRA_COMPONENT_DIRS and no checkout of this repository.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(idf_component_manager)
