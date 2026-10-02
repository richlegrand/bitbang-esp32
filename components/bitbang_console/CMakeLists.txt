idf_component_register(
    SRCS "src/bitbang_console.c" "src/console_stream.c"
    INCLUDE_DIRS "include"
    REQUIRES bitbang_signaling esp_psram json
    PRIV_REQUIRES vfs
)
