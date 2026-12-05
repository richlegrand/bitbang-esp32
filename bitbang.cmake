# BitBang for an ESP-IDF project. Include it from the project's top-level
# CMakeLists.txt, before project.cmake:
#
#     include(path/to/bitbang-esp32/bitbang.cmake)
#     include($ENV{IDF_PATH}/tools/cmake/project.cmake)
#
# It adds our components to EXTRA_COMPONENT_DIRS, and the parts of the KVS
# WebRTC ESP port (the third_party/kvs-webrtc-esp submodule) that BitBang
# uses. Set the KVS_ESP_PORT environment variable to use another checkout's
# esp_port directory instead, for example while working on the fork itself.

set(BITBANG_ROOT "${CMAKE_CURRENT_LIST_DIR}")

if(DEFINED ENV{KVS_ESP_PORT})
    set(KVS_ESP_PORT "$ENV{KVS_ESP_PORT}")
else()
    set(KVS_ESP_PORT "${BITBANG_ROOT}/third_party/kvs-webrtc-esp/esp_port")
endif()

if(NOT EXISTS "${KVS_ESP_PORT}/components/app_webrtc")
    message(FATAL_ERROR
        "KVS ESP port not found at ${KVS_ESP_PORT}. In ${BITBANG_ROOT}, run "
        "git submodule update --init --recursive "
        "(or set KVS_ESP_PORT to another checkout's esp_port directory).")
endif()
message(STATUS "bitBang: KVS ESP port at ${KVS_ESP_PORT}")

# Only the KVS components BitBang uses; their manifests bring in what they in
# turn depend on. The rest of the port (its media_stream encoders and camera,
# the esp_hosted bridge for two-chip designs, the P4 board support) would
# otherwise be built into every project and show up in menuconfig, where its
# settings do nothing for a BitBang device.
list(APPEND EXTRA_COMPONENT_DIRS "${BITBANG_ROOT}/components")
foreach(kvs_component app_webrtc kvs_webrtc kvs_utils)
    list(APPEND EXTRA_COMPONENT_DIRS "${KVS_ESP_PORT}/components/${kvs_component}")
endforeach()

# The settings BitBang needs, plus its measured tuning. List it first in
# SDKCONFIG_DEFAULTS so the project's own files override it:
#
#     set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")
#
# IDF also reads sdkconfig.bitbang.<target> next to it, when one exists.
set(BITBANG_SDKCONFIG_DEFAULTS "${BITBANG_ROOT}/sdkconfig.bitbang")

# One image per chip, for a program that doesn't depend on the board; see the
# file. After BitBang's, before the project's own.
set(BITBANG_SDKCONFIG_GENERIC "${BITBANG_ROOT}/sdkconfig.generic")
