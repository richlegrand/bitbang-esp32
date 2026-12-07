# The registry and the dispatch are portable C: standard headers, cJSON and one
# recursive mutex, and persist.c beside it is the same -- what a value is worth
# between boots, which tables to ask and in what order. Two things are not, and
# each is swapped on the linux target so the component still builds for host
# tests:
#
#   builtins.c    reads netif, Wi-Fi and heap_caps, so it is left out entirely
#   store_nvs.c   is flash, and store_mem.c answers the same two functions out
#                 of memory for the life of the process
#
# That split is worth stating rather than just doing: it says which half of this
# component is protocol and which half is this device, and the protocol half is
# the one worth testing without hardware. See host_test/, and settings_store.h
# for why keeping a value is only two functions wide.
if("${IDF_TARGET}" STREQUAL "linux")
    idf_component_register(
        SRCS "src/bitbang_settings.c" "src/persist.c" "src/store_mem.c"
        INCLUDE_DIRS "include"
        REQUIRES bitbang_access esp_timer json
    )
else()
    idf_component_register(
        SRCS "src/bitbang_settings.c" "src/persist.c" "src/builtins.c" "src/store_nvs.c"
        INCLUDE_DIRS "include"
        REQUIRES bitbang_access bitbang_signaling esp_netif esp_timer esp_wifi json nvs_flash
    )
    # The settings page and panel, served by the device; not in host tests.
    # bitbang_embed_web is bitbang_httpd's (its project_include.cmake).
    bitbang_embed_web(bitbang_settings)
endif()

# Debug messages compiled in, off until the log level is raised at runtime.
target_compile_definitions(${COMPONENT_LIB} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_DEBUG)
