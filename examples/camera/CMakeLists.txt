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

# An image is for one board, chosen here and nowhere else: its id names a
# file in boards/ (the web installer's board id), which sets the chip and the
# board, and the image is named camera-<id>. Without one, the ESP32-S3-EYE.
# Each board wants a build folder and sdkconfig of its own, so two boards'
# builds don't overwrite each other:
#
#   idf.py -B build-xiao -D SDKCONFIG=$PWD/sdkconfig.xiao \
#          -D BITBANG_BOARD=xiao-esp32s3-sense flash monitor
#
# BITBANG_OVERLAYS, comma-separated names in overlays/, layers small changes
# on top, in order: -D BITBANG_OVERLAYS=esp32-rev3.
if(NOT BITBANG_BOARD)
    set(BITBANG_BOARD esp32s3-eye)
endif()
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/boards/${BITBANG_BOARD}.defaults")
    file(GLOB known RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/boards" "boards/*.defaults")
    string(REPLACE ".defaults" "" known "${known}")
    message(FATAL_ERROR "no board ${BITBANG_BOARD}; boards/ has ${known}")
endif()

# The board's chip is the target. ESP-IDF would otherwise guess it from any
# sdkconfig lying in this folder before reading the board's file, and build
# an ESP32 board for the S3 because an S3 was built here last.
file(STRINGS "boards/${BITBANG_BOARD}.defaults" target_line REGEX "^CONFIG_IDF_TARGET=")
if(target_line)
    string(REGEX REPLACE "^CONFIG_IDF_TARGET=\"([^\"]+)\".*" "\\1" board_target "${target_line}")
    if(IDF_TARGET AND NOT IDF_TARGET STREQUAL board_target)
        message(FATAL_ERROR "${BITBANG_BOARD} is an ${board_target}, not an ${IDF_TARGET}")
    endif()
    set(IDF_TARGET "${board_target}")
endif()

# The layers, each overriding the ones before (sdkconfig.defaults has the
# list). ESP-IDF adds sdkconfig.defaults.<chip> after sdkconfig.defaults.
set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults"
                       "boards/${BITBANG_BOARD}.defaults")
if(BITBANG_OVERLAYS)
    string(REPLACE "," ";" overlays "${BITBANG_OVERLAYS}")
    foreach(overlay ${overlays})
        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/overlays/${overlay}.defaults")
            message(FATAL_ERROR "no overlays/${overlay}.defaults")
        endif()
        list(APPEND SDKCONFIG_DEFAULTS "overlays/${overlay}.defaults")
    endforeach()
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.defaults.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(camera-${BITBANG_BOARD})

# The defaults only fill in what an sdkconfig doesn't have yet, so a build
# folder set up for one board keeps that board when asked for another, and
# menuconfig can change it behind the image's name. Either way the image
# would be named for one board and built for another: refuse.
idf_build_get_property(sdkconfig_cmake SDKCONFIG_CMAKE)
include("${sdkconfig_cmake}")
string(TOUPPER "${BITBANG_BOARD}" board_symbol)
string(REPLACE "-" "_" board_symbol "${board_symbol}")
if(NOT CONFIG_BITBANG_CAMERA_BOARD_${board_symbol})
    message(FATAL_ERROR "this build's sdkconfig is for another board than "
            "${BITBANG_BOARD}. Give each board its own build folder and "
            "sdkconfig (-B and -D SDKCONFIG), or delete them to start over; "
            "choose the board with -D BITBANG_BOARD, not in menuconfig.")
endif()
