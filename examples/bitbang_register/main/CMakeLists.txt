idf_component_register(
    SRCS "bitbang_register_main.c"
    INCLUDE_DIRS "."
    REQUIRES kvs_utils bitbang_signaling app_webrtc kvs_webrtc nvs_flash esp_wifi esp_netif esp_event esp_app_format
)
