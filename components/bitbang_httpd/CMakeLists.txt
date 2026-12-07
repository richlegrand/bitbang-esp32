idf_component_register(
    SRCS "src/bitbang_httpd.c" "src/bitbang_httpd_direct.c"
    INCLUDE_DIRS "include"
    REQUIRES bitbang_signaling bitbang_settings bitbang_ota bitbang_console esp_http_client esp_http_server json vfs
)

# Debug messages compiled in, off until the log level is raised at runtime.
target_compile_definitions(${COMPONENT_LIB} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_DEBUG)
