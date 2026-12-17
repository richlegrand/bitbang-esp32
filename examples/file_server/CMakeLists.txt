cmake_minimum_required(VERSION 3.16)

# Our components and the KVS WebRTC ESP port; see bitbang.cmake.
include("${CMAKE_CURRENT_SOURCE_DIR}/../../bitbang.cmake")

# BitBang's settings first, then one image per chip (sdkconfig.generic), so
# this example's own override both. Wi-Fi credentials are not tracked; keep
# them in sdkconfig.defaults.local.
set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "${BITBANG_SDKCONFIG_GENERIC}"
    "sdkconfig.defaults")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.defaults.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(file_server)

# The images and index.html the file server hands out. Built into a SPIFFS
# image and flashed alongside the app.
spiffs_create_partition_image(storage ${CMAKE_CURRENT_SOURCE_DIR}/spiffs_image FLASH_IN_PROJECT)
