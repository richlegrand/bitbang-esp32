idf_component_register(
    SRCS "repl_main.c"
    INCLUDE_DIRS "."
    REQUIRES bitbang bitbang_console bitbang_settings bitbang_signaling app_webrtc
             kvs_webrtc kvs_utils console nvs_flash esp_wifi esp_netif esp_event
             esp_app_format esp_timer esp_http_server bitbang_httpd json
)

# The page: every file in web/, compressed where it helps (gzip for text).
bitbang_embed_web(repl DIR web)
