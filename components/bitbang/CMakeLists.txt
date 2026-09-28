idf_component_register(
    SRCS "src/bitbang.c"
    INCLUDE_DIRS "include"
    REQUIRES bitbang_signaling bitbang_stream bitbang_httpd bitbang_settings
             bitbang_console bitbang_ota app_webrtc kvs_webrtc
             esp_wifi esp_netif esp_event nvs_flash app_update
)
