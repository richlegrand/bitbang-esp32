idf_component_register(
    SRCS "src/bitbang_identity.c"
         "src/bitbang_verify.c"
         "src/bb_peer.c"
         "src/verify_binding.c"
         "src/bitbang_protocol.c"
         "src/bitbang_conversion.c"
         "src/bitbang_signaling_interface.c"
         "src/config_check.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"  # bitbang_conversion.h and bb_peer.h stay internal
    REQUIRES bitbang_access app_webrtc esp_websocket_client esp-tls json mbedtls esp_hw_support nvs_flash esp_timer
)

# Debug messages compiled in, off until the log level is raised at runtime.
target_compile_definitions(${COMPONENT_LIB} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_DEBUG)
