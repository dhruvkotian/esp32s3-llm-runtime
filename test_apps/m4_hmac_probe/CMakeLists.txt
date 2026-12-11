cmake_minimum_required(VERSION 3.16)

# H1 HMAC known-answer probe for the qualification KEY2.
#
# The probe derives K_state exactly as the provisioning-state port does:
# esp_hmac_calculate() in upstream mode over the 24-byte domain, then
# HMAC-SHA256 over the 96 field bytes with the derived key. It opens no NVS,
# writes no flash and touches no eFuse. It only reads the HMAC peripheral.
set(IDF_TARGET "esp32s3")

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_provisioning"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/m4_generation")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m4_hmac_probe)
