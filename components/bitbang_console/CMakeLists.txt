idf_component_register(
    SRCS "src/bitbang_console.c" "src/console_stream.c" "src/console_crash.c"
    INCLUDE_DIRS "include"
    REQUIRES bitbang_signaling esp_psram json
    PRIV_REQUIRES vfs nvs_flash esp_app_format esp_rom esp_mm espcoredump spi_flash
)

# The component's browser files, served by the device (bitbang_httpd/project_include.cmake).
bitbang_embed_web(bitbang_console)

# Debug messages compiled in, off until the log level is raised at runtime.
target_compile_definitions(${COMPONENT_LIB} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_DEBUG)
