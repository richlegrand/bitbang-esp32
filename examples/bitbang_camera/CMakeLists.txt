cmake_minimum_required(VERSION 3.16)

# Three component trees: ours, the vendored KVS WebRTC ESP port, and the
# camera driver. Override either path with an environment variable.
if(DEFINED ENV{KVS_ESP_PORT})
    set(KVS_ESP_PORT "$ENV{KVS_ESP_PORT}")
else()
    set(KVS_ESP_PORT "${CMAKE_CURRENT_SOURCE_DIR}/../../../kvs-webrtc-esp/esp_port")
endif()
if(DEFINED ENV{ESP32_CAMERA})
    set(ESP32_CAMERA "$ENV{ESP32_CAMERA}")
else()
    set(ESP32_CAMERA "${CMAKE_CURRENT_SOURCE_DIR}/../../../esp32-camera")
endif()

foreach(dir "${KVS_ESP_PORT}/components/app_webrtc" "${ESP32_CAMERA}/driver")
    if(NOT EXISTS "${dir}")
        message(FATAL_ERROR "missing dependency: ${dir}")
    endif()
endforeach()

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_SOURCE_DIR}/../../components"
    "${KVS_ESP_PORT}/components"
    "${ESP32_CAMERA}")

# Wi-Fi credentials are not tracked; keep them in sdkconfig.defaults.local.
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.defaults.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bitbang_camera)
