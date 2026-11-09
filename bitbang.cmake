# BitBang for an ESP-IDF project. Include it from the project's top-level
# CMakeLists.txt, before project.cmake:
#
#     include(path/to/bitbang-esp32/bitbang.cmake)
#     include($ENV{IDF_PATH}/tools/cmake/project.cmake)
#
# It adds two component trees to EXTRA_COMPONENT_DIRS: ours, and the KVS
# WebRTC ESP port from the third_party/kvs-webrtc-esp submodule. Set the
# KVS_ESP_PORT environment variable to use another checkout's esp_port
# directory instead, for example while working on the fork itself.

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
message(STATUS "BitBang: KVS ESP port at ${KVS_ESP_PORT}")

list(APPEND EXTRA_COMPONENT_DIRS
    "${BITBANG_ROOT}/components"
    "${KVS_ESP_PORT}/components")

# The settings BitBang needs, plus its measured tuning. List it first in
# SDKCONFIG_DEFAULTS so the project's own files override it:
#
#     set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")
#
# IDF also reads sdkconfig.bitbang.<target> next to it, when one exists.
set(BITBANG_SDKCONFIG_DEFAULTS "${BITBANG_ROOT}/sdkconfig.bitbang")
