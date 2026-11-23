idf_component_register(
    SRCS "src/bitbang_console.c" "src/console_stream.c" "src/console_crash.c"
    INCLUDE_DIRS "include"
    REQUIRES bitbang_signaling esp_psram json
    PRIV_REQUIRES vfs nvs_flash esp_app_format esp_rom esp_mm espcoredump spi_flash
)

# The component's browser files, served by the device (bitbang_httpd/web_embed.cmake).
include(${CMAKE_CURRENT_LIST_DIR}/../bitbang_httpd/web_embed.cmake)
bitbang_embed_web(bitbang_console)
