idf_component_register(
    SRCS "bitbang_bench_main.c" "bench.c" "udp_bench.c"
    INCLUDE_DIRS "."
    REQUIRES json lwip esp_wifi mbedtls kvs_utils bitbang_signaling app_webrtc kvs_webrtc nvs_flash esp_wifi esp_netif esp_event esp_app_format esp_timer
)
