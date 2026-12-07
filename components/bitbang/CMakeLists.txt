# This component's Kconfig.projbuild holds the whole BitBang menu and sources
# the other components' Kconfig.in. (It was a Kconfig per component until
# 2026-11-11; this comment also makes an older build folder reconfigure, since
# it would otherwise still list those files and fail.)
idf_component_register(
    SRCS "src/bitbang.c" "src/bb_wifi.c" "src/bb_portal.c" "src/bb_serial.c"
         "src/bb_led.c" "src/bb_memory.c"
    INCLUDE_DIRS "include"
    # The provisioning page, served by the device when it has no network to
    # fetch one from.
    EMBED_TXTFILES "src/portal.html"
    REQUIRES bitbang_signaling bitbang_stream bitbang_httpd bitbang_settings
             bitbang_console bitbang_ota app_webrtc kvs_webrtc
             esp_wifi esp_netif esp_event nvs_flash esp_driver_gpio
             esp_http_server esp_timer json lwip bootloader_support
             espressif__qrcode
)

# The component's browser files, served by the device (bitbang_httpd/project_include.cmake).
bitbang_embed_web(bitbang)

# Debug messages compiled in, off until the log level is raised at runtime.
target_compile_definitions(${COMPONENT_LIB} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_DEBUG)

# The packet path at -O2 when the build is for size (sdkconfig.bitbang). Run
# at the end of configuration, since some of these components' targets don't
# exist yet when this file is processed. The later -O on the command line
# wins. usrsctp itself stays at -Os: measured, that cost nothing.
function(bitbang_packet_path_o2)
    foreach(comp lwip kvs_webrtc esp_usrsctp bitbang_stream)
        idf_component_get_property(lib ${comp} COMPONENT_LIB)
        if(lib AND TARGET ${lib})
            target_compile_options(${lib} PRIVATE -O2)
        endif()
    endforeach()
    foreach(t mbedtls mbedcrypto mbedx509)
        if(TARGET ${t})
            target_compile_options(${t} PRIVATE -O2)
        endif()
    endforeach()
endfunction()
if(CONFIG_COMPILER_OPTIMIZATION_SIZE)
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.19)
        cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL bitbang_packet_path_o2)
    else()
        message(STATUS "bitBang: CMake ${CMAKE_VERSION} can't defer; the packet path stays at -Os")
    endif()
endif()
