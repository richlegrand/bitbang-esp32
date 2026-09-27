idf_component_register(
    SRCS "settings_demo_main.c" "settings_table.c" "landing_server.c"
    INCLUDE_DIRS "."
    REQUIRES bitbang bitbang_settings bitbang_signaling app_webrtc kvs_webrtc kvs_utils
             nvs_flash esp_wifi esp_netif esp_event esp_app_format esp_timer
             esp_http_server bitbang_httpd
)
