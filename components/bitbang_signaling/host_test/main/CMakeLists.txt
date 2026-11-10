idf_component_register(
    SRCS "test_binding.c" "../../src/verify_binding.c"
    INCLUDE_DIRS "../../src"
    REQUIRES unity json mbedtls
    WHOLE_ARCHIVE
)
