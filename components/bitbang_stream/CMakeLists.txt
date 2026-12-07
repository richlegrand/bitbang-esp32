idf_component_register(
    SRCS "src/bitbang_stream.c"
    INCLUDE_DIRS "include"
    REQUIRES app_webrtc esp_timer
)

# The component's browser files, served by the device (bitbang_httpd/project_include.cmake).
bitbang_embed_web(bitbang_stream)

# Debug messages compiled in, off until the log level is raised at runtime.
target_compile_definitions(${COMPONENT_LIB} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_DEBUG)
