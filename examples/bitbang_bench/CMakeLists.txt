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

# Applied to every component, not just mbedtls: MBEDTLS_GCM_LARGE_TABLE
# changes the size of mbedtls_gcm_context, so a translation unit that does not
# see it would disagree about the struct.
idf_build_set_property(COMPILE_OPTIONS
    "-DMBEDTLS_USER_CONFIG_FILE=\"${CMAKE_CURRENT_LIST_DIR}/mbedtls_user_config.h\"" APPEND)

project(bitbang_bench)
