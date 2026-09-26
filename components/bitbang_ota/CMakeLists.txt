idf_component_register(
    SRCS "src/bitbang_ota.c"
    INCLUDE_DIRS "include"
    REQUIRES app_update esp_app_format json
)
