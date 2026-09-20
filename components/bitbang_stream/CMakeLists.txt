idf_component_register(
    SRCS "src/bitbang_stream.c"
    INCLUDE_DIRS "include"
    REQUIRES app_webrtc esp_timer
)
