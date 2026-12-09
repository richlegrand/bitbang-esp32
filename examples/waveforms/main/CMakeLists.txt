idf_component_register(
    SRCS "io_main.c" "io_pins.c" "io_history.c" "io_capture.c"
    INCLUDE_DIRS "."
    REQUIRES bitbang bitbang_settings esp_http_server esp_driver_gpio esp_driver_ledc
             esp_driver_gptimer esp_driver_mcpwm esp_hw_support esp_timer json nvs_flash esp_app_format
)

# The page: every file in web/, compressed where it helps (gzip for text).
bitbang_embed_web(waveforms DIR web)
