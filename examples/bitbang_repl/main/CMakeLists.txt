idf_component_register(
    SRCS "repl_main.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "web/index.html"
    REQUIRES bitbang bitbang_console bitbang_settings bitbang_signaling app_webrtc
             kvs_webrtc kvs_utils console nvs_flash esp_wifi esp_netif esp_event
             esp_app_format esp_timer esp_http_server bitbang_httpd json
)
