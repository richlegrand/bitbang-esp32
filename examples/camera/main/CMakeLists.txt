idf_component_register(
    SRCS "camera_main.c" "board.c" "camera_server.c" "camera_settings.c" "flash.c" "audio_stream.c"
         "display.c"
    INCLUDE_DIRS "."
    REQUIRES bitbang app_webrtc bitbang_signaling bitbang_stream bitbang_httpd bitbang_ota bitbang_settings bitbang_console kvs_webrtc kvs_utils json app_update esp_driver_tsens
             nvs_flash esp_wifi esp_netif esp_event esp_app_format
             esp_http_server esp32-camera esp_timer esp_driver_i2s esp_driver_ledc
             esp_lcd esp_driver_spi esp_driver_gpio
)

# The page: every file in web/, compressed where it helps (gzip for text).
bitbang_embed_web(camera DIR web)

# Debug messages compiled in, off until the log level is raised at runtime.
target_compile_definitions(${COMPONENT_LIB} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_DEBUG)
