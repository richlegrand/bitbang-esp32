idf_component_register(
    SRCS "settings_tour_main.c" "settings_table.c" "landing_server.c"
    INCLUDE_DIRS "."
    REQUIRES bitbang bitbang_settings json nvs_flash esp_app_format esp_timer
             esp_http_server
    EMBED_TXTFILES "web/index.html"
)
