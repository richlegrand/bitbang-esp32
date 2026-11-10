idf_component_register(
    SRCS "bitbang_file_server_main.c" "file_server.c" "mount.c" "loopback_bench.c"
    INCLUDE_DIRS "."
    REQUIRES bitbang bitbang_settings app_webrtc kvs_utils
             nvs_flash esp_app_format esp_http_server esp_http_client esp_timer
             spiffs fatfs sdmmc
    EMBED_FILES "favicon.ico" "upload_script.html"
)
