idf_component_register(
    SRCS "hello_main.c"
    INCLUDE_DIRS "."
    REQUIRES bitbang bitbang_settings esp_http_server
             nvs_flash esp_app_format
)
