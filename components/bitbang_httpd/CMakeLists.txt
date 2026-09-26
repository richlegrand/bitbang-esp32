idf_component_register(
    SRCS "src/bitbang_httpd.c" "src/bitbang_httpd_direct.c"
    INCLUDE_DIRS "include"
    REQUIRES bitbang_signaling bitbang_settings bitbang_ota bitbang_console esp_http_client esp_http_server json vfs
)
