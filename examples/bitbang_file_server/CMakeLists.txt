cmake_minimum_required(VERSION 3.16)

# Two component trees: ours, and the vendored KVS WebRTC ESP port that
# supplies app_webrtc / kvs_webrtc. Set KVS_ESP_PORT to point at a checkout
# elsewhere; the default is the sibling layout this was developed in.
if(DEFINED ENV{KVS_ESP_PORT})
    set(KVS_ESP_PORT "$ENV{KVS_ESP_PORT}")
else()
    set(KVS_ESP_PORT "${CMAKE_CURRENT_SOURCE_DIR}/../../../kvs-webrtc-esp/esp_port")
endif()

if(NOT EXISTS "${KVS_ESP_PORT}/components/app_webrtc")
    message(FATAL_ERROR
        "KVS ESP port not found at ${KVS_ESP_PORT}. "
        "Clone the beta-reference-esp-port branch and set KVS_ESP_PORT to its esp_port directory.")
endif()

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_SOURCE_DIR}/../../components"
    "${KVS_ESP_PORT}/components")

# Wi-Fi credentials are not tracked; keep them in sdkconfig.defaults.local.
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.defaults.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bitbang_file_server)

# The images and index.html the file server hands out. Built into a SPIFFS
# image and flashed alongside the app.
spiffs_create_partition_image(storage ${CMAKE_CURRENT_SOURCE_DIR}/spiffs_image FLASH_IN_PROJECT)
