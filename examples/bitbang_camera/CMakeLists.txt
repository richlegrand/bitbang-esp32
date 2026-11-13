cmake_minimum_required(VERSION 3.16)

# Our components and the KVS WebRTC ESP port; see bitbang.cmake.
include("${CMAKE_CURRENT_SOURCE_DIR}/../../bitbang.cmake")

# The camera driver comes from the component registry, pinned in
# main/idf_component.yml. To build against a checkout instead, for example
# while working on the driver, set ESP32_CAMERA to it: a local component of the
# same name takes the registry's place.
if(DEFINED ENV{ESP32_CAMERA})
    if(NOT EXISTS "$ENV{ESP32_CAMERA}/driver")
        message(FATAL_ERROR "ESP32_CAMERA has no driver/: $ENV{ESP32_CAMERA}")
    endif()
    list(APPEND EXTRA_COMPONENT_DIRS "$ENV{ESP32_CAMERA}")
endif()

# BitBang's settings first, so this example's own override them. Wi-Fi
# credentials are not tracked; keep them in sdkconfig.defaults.local.
set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")

# sdkconfig.defaults is the ESP32-S3-EYE. For another board, name its file in
# boards/ and give it a build folder and sdkconfig of its own, so the two
# boards' builds do not overwrite each other:
#
#   idf.py -B build-xiao -D SDKCONFIG=sdkconfig.board-xiao \
#          -D BITBANG_BOARD=xiao_esp32s3_sense flash monitor
#
# Several names, comma-separated, are layered in order, so a small overlay can
# go on top of a board: -D BITBANG_BOARD=esp32cam,esp32_rev3.
if(BITBANG_BOARD)
    string(REPLACE "," ";" bitbang_boards "${BITBANG_BOARD}")
    foreach(board ${bitbang_boards})
        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/boards/${board}.defaults")
            message(FATAL_ERROR "no boards/${board}.defaults")
        endif()
        list(APPEND SDKCONFIG_DEFAULTS "boards/${board}.defaults")
    endforeach()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.defaults.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bitbang_camera)
