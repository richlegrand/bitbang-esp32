cmake_minimum_required(VERSION 3.16)

# Our components and the KVS WebRTC ESP port; see bitbang.cmake.
include("${CMAKE_CURRENT_SOURCE_DIR}/../../bitbang.cmake")

# The camera driver. Override its path with ESP32_CAMERA.
if(DEFINED ENV{ESP32_CAMERA})
    set(ESP32_CAMERA "$ENV{ESP32_CAMERA}")
else()
    set(ESP32_CAMERA "${CMAKE_CURRENT_SOURCE_DIR}/../../../esp32-camera")
endif()
if(NOT EXISTS "${ESP32_CAMERA}/driver")
    message(FATAL_ERROR "missing dependency: ${ESP32_CAMERA}/driver")
endif()
list(APPEND EXTRA_COMPONENT_DIRS "${ESP32_CAMERA}")

# BitBang's settings first, so this example's own override them. Wi-Fi
# credentials are not tracked; keep them in sdkconfig.defaults.local.
set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.defaults.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bitbang_camera)
