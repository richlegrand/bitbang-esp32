idf_component_register(
    SRCS "src/bitbang_httpd.c"
    INCLUDE_DIRS "include"
    REQUIRES bitbang_signaling esp_http_client json
)
