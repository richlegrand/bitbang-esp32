idf_component_register(
    SRCS "hello_main.c" "led.c"
    INCLUDE_DIRS "."
    REQUIRES bitbang bitbang_settings esp_http_server esp_driver_gpio
             nvs_flash esp_app_format
)
