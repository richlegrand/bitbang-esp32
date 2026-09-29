# The registry and the dispatch are portable C: standard headers, cJSON and one
# recursive mutex. builtins.c is not -- it reads netif and heap_caps -- so on the
# linux target it is left out and the component builds for host tests.
#
# That split is worth stating rather than just doing: it says which half of this
# component is protocol and which half is this device, and the protocol half is
# the one worth testing without hardware. See host_test/.
if("${IDF_TARGET}" STREQUAL "linux")
    idf_component_register(
        SRCS "src/bitbang_settings.c"
        INCLUDE_DIRS "include"
        REQUIRES json
    )
else()
    idf_component_register(
        SRCS "src/bitbang_settings.c" "src/builtins.c"
        INCLUDE_DIRS "include"
        REQUIRES bitbang_signaling esp_netif json
    )
endif()
