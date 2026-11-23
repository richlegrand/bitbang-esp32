idf_component_register(
    SRCS "src/bitbang_stream.c"
    INCLUDE_DIRS "include"
    REQUIRES app_webrtc esp_timer
)

# The component's browser files, served by the device (bitbang_httpd/web_embed.cmake).
include(${CMAKE_CURRENT_LIST_DIR}/../bitbang_httpd/web_embed.cmake)
bitbang_embed_web(bitbang_stream)
