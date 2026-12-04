idf_component_register(
    SRCS "src/bitbang_identity.c"
         "src/bitbang_verify.c"
         "src/verify_binding.c"
         "src/bitbang_protocol.c"
         "src/bitbang_conversion.c"
         "src/bitbang_signaling_interface.c"
         "src/config_check.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"  # bitbang_conversion.h stays internal
    REQUIRES bitbang_access app_webrtc esp_websocket_client esp-tls json mbedtls esp_hw_support nvs_flash esp_timer
)
