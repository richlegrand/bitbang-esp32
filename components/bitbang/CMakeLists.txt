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
