idf_component_register(
    SRCS "src/bitbang_settings.c" "src/builtins.c"
    INCLUDE_DIRS "include"
    REQUIRES bitbang_signaling esp_netif json
)
