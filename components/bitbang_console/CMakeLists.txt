idf_component_register(
    SRCS "src/bitbang_console.c" "src/console_stream.c" "src/console_crash.c"
    INCLUDE_DIRS "include"
    REQUIRES bitbang_signaling esp_psram json
    PRIV_REQUIRES vfs nvs_flash esp_app_format esp_rom esp_mm espcoredump spi_flash
)
